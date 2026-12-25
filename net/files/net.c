/*
 * net - one command for the network of Kosmos Linux.
 *
 * A front end without a daemon of its own. Behind it, each piece does
 * one job: dhcp(8) gets the address on every interface, wpa_supplicant
 * joins the wifi networks and `wpa_cli -a` starts dhcp when it does.
 *
 * It talks to wpa_supplicant over its control socket instead of running
 * wpa_cli, so passwords never show up in the process list.
 */

#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef SYSNET
#define SYSNET "/sys/class/net"
#endif
#ifndef STATIC_DIR
#define STATIC_DIR "/etc/sysconfig"
#endif
#define RUN_DIR   "/run/net"
#define WPA_DIR   "/run/wpa_supplicant"
#define WPA_CONF  "/etc/wpa_supplicant.conf"
#define DHCP      "/usr/sbin/dhcp"
#define WPA       "/usr/sbin/wpa_supplicant"
#define WPA_CLI   "/usr/sbin/wpa_cli"
#define ACTION    "/usr/lib/net/wifi-action"

#define MAX_IF    32
#define MAX_AP    256
#define MAX_KNOWN 256
#define SSID_LEN  32
#define REPLY     8192

#define JOIN_WAIT 30   /* seconds to join a network */
#define ADDR_WAIT 20   /* seconds to get an address */
#define SCAN_WAIT 12

struct ssid {
	unsigned char b[SSID_LEN];
	size_t len;
};

struct ap {
	struct ssid ssid;
	int level, freq;
	char flags[256];
};

struct known {
	int id, current, disabled;
	struct ssid ssid;
};

static volatile sig_atomic_t interrupted;
static char ctl_path[108];          /* our end of the control socket */

static void cleanup(void)
{
	if (ctl_path[0])
		unlink(ctl_path);
}

static void on_int(int sig)
{
	(void)sig;
	interrupted = 1;
}

static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fflush(stdout);
	fprintf(stderr, "net: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(1);
}

static void need_root(void)
{
	if (geteuid() != 0)
		die("must run as root (doas net ...)");
}

static time_t now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

/* ---- interfaces ----------------------------------------------------- */

static int exists(const char *fmt, const char *arg)
{
	char path[600];
	struct stat st;

	snprintf(path, sizeof(path), fmt, arg);
	return stat(path, &st) == 0;
}

static int is_wifi(const char *ifn)
{
	return exists(SYSNET "/%s/phy80211", ifn);
}

/* The LFS network script owns interfaces with a fixed address. */
static int is_static(const char *ifn)
{
	char path[600], line[256];
	int on = 0;
	FILE *f;

	snprintf(path, sizeof(path), STATIC_DIR "/ifconfig.%s", ifn);
	if (!(f = fopen(path, "r")))
		return 0;
	while (fgets(line, sizeof(line), f))
		if (strncmp(line, "ONBOOT=", 7) == 0)
			on = !!strpbrk(line + 7, "yY");
	fclose(f);
	return on;
}

static int by_name(const void *a, const void *b)
{
	return strcmp(a, b);
}

/* The real cards: ethernet type and a device behind them. */
static int list_ifs(char names[][IFNAMSIZ])
{
	DIR *d = opendir(SYSNET);
	struct dirent *de;
	char path[600];
	int n = 0, type;
	FILE *f;

	while (d && n < MAX_IF && (de = readdir(d))) {
		if (de->d_name[0] == '.' || strlen(de->d_name) >= IFNAMSIZ ||
		    !exists(SYSNET "/%s/device", de->d_name))
			continue;
		snprintf(path, sizeof(path), SYSNET "/%s/type", de->d_name);
		if (!(f = fopen(path, "r")))
			continue;
		if (fscanf(f, "%d", &type) == 1 && type == ARPHRD_ETHER)
			strcpy(names[n++], de->d_name);
		fclose(f);
	}
	if (d)
		closedir(d);
	qsort(names, (size_t)n, IFNAMSIZ, by_name);
	return n;
}

static void link_down(const char *ifn)
{
	struct ifreq ifr;
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifn);
	if (fd < 0)
		return;
	if (ioctl(fd, SIOCGIFFLAGS, &ifr) == 0) {
		ifr.ifr_flags = (short)(ifr.ifr_flags & ~IFF_UP);
		ioctl(fd, SIOCSIFFLAGS, &ifr);
	}
	close(fd);
}

static int link_flags(const char *ifn)
{
	struct ifreq ifr;
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), r;

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifn);
	r = fd < 0 ? -1 : ioctl(fd, SIOCGIFFLAGS, &ifr);
	if (fd >= 0)
		close(fd);
	return r < 0 ? 0 : ifr.ifr_flags;
}

/* Print the IPv4 addresses of an interface; returns how many. */
static int addresses(const char *ifn, int print)
{
	struct ifaddrs *all, *a;
	char buf[INET_ADDRSTRLEN];
	int n = 0;

	if (getifaddrs(&all) < 0)
		return 0;
	for (a = all; a; a = a->ifa_next) {
		if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET ||
		    strcmp(a->ifa_name, ifn) != 0)
			continue;
		inet_ntop(AF_INET,
			&((struct sockaddr_in *)(void *)a->ifa_addr)->sin_addr,
			buf, sizeof(buf));
		if (print)
			printf("  %s", buf);
		n++;
	}
	freeifaddrs(all);
	return n;
}

/* ---- processes ------------------------------------------------------ */

/* Run a program and wait; daemons return when they are in place. */
static int run(const char *const argv[])
{
	pid_t pid = fork();
	int st;

	if (pid < 0)
		return -1;
	if (pid == 0) {
		execv(argv[0], (char *const *)argv);
		fprintf(stderr, "net: %s: %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR)
			return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* The pid of dhcp on an interface, 0 if none. It holds a lock while alive. */
static pid_t dhcp_pid(const char *ifn)
{
	char path[300], buf[32] = "";
	int fd, busy;
	long pid = 0;

	snprintf(path, sizeof(path), RUN_DIR "/%s.pid", ifn);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	busy = flock(fd, LOCK_SH | LOCK_NB) < 0;
	if (busy && read(fd, buf, sizeof(buf) - 1) > 0)
		pid = atol(buf);
	close(fd);
	return pid > 1 ? (pid_t)pid : 0;
}

/*
 * The pid in a file written by a program that takes no lock, checked
 * against its command name so that a reused number is never killed.
 */
static pid_t pid_of(const char *path, const char *name)
{
	char buf[64] = "", comm[300];
	long pid = 0;
	FILE *f = fopen(path, "r");

	if (!f)
		return 0;
	if (fscanf(f, "%ld", &pid) != 1)
		pid = 0;
	fclose(f);
	if (pid <= 1)
		return 0;
	snprintf(comm, sizeof(comm), "/proc/%ld/comm", pid);
	if (!(f = fopen(comm, "r")))
		return 0;
	if (!fgets(buf, sizeof(buf), f))
		buf[0] = 0;
	fclose(f);
	buf[strcspn(buf, "\n")] = 0;
	return strcmp(buf, name) == 0 ? (pid_t)pid : 0;
}

static void stop_pid(pid_t pid)
{
	int i;

	if (!pid || kill(pid, SIGTERM) < 0)
		return;
	for (i = 0; i < 50 && kill(pid, 0) == 0; i++)
		usleep(100000);
}

static void start_dhcp(const char *ifn)
{
	const char *argv[] = { DHCP, ifn, NULL };

	if (!dhcp_pid(ifn))
		run(argv);
}

/* ---- wpa_supplicant ------------------------------------------------- */

static int ctl_open(const char *ifn)
{
	struct sockaddr_un me, to;
	static int serial;
	int fd;

	memset(&me, 0, sizeof(me));
	memset(&to, 0, sizeof(to));
	me.sun_family = to.sun_family = AF_UNIX;
	mkdir(RUN_DIR, 0755);
	cleanup();
	snprintf(me.sun_path, sizeof(me.sun_path), RUN_DIR "/ctl.%ld.%d",
		(long)getpid(), serial++);
	snprintf(to.sun_path, sizeof(to.sun_path), WPA_DIR "/%s", ifn);
	fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	unlink(me.sun_path);
	if (bind(fd, (struct sockaddr *)&me, sizeof(me)) < 0) {
		close(fd);
		return -1;
	}
	strcpy(ctl_path, me.sun_path);
	if (connect(fd, (struct sockaddr *)&to, sizeof(to)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* One event or reply, NUL-terminated. Returns its length or -1. */
static ssize_t ctl_read(int fd, char *buf, size_t len, int ms)
{
	struct pollfd p = { fd, POLLIN, 0 };
	ssize_t n;

	if (poll(&p, 1, ms) <= 0)
		return -1;
	n = recv(fd, buf, len - 1, 0);
	if (n < 0)
		return -1;
	buf[n] = 0;
	return n;
}

/* Send a command and wait for its reply. Do not use on an event socket. */
static int ctl(int fd, char *reply, const char *fmt, ...)
{
	char cmd[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(cmd, sizeof(cmd), fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= sizeof(cmd) ||
	    send(fd, cmd, (size_t)n, 0) < 0)
		return -1;
	explicit_bzero(cmd, sizeof(cmd));
	return ctl_read(fd, reply, REPLY, 10000) < 0 ? -1 : 0;
}

static int ctl_ok(int fd, const char *cmd, int id)
{
	char r[REPLY];

	return ctl(fd, r, "%s %d", cmd, id) == 0 && strncmp(r, "OK", 2) == 0;
}

/*
 * Is this line that event? They come as "<3>NAME ...". Only the start
 * counts: the rest may hold the name of somebody's network.
 */
static int event(const char *line, const char *name)
{
	if (line[0] == '<' && (line = strchr(line, '>')))
		return strncmp(line + 1, name, strlen(name)) == 0;
	return 0;
}

static int hexval(int c)
{
	return c >= '0' && c <= '9' ? c - '0' :
		c >= 'a' && c <= 'f' ? c - 'a' + 10 :
		c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* Undo the escaping wpa_supplicant uses for names (printf_encode). */
static void decode(const char *s, struct ssid *out)
{
	out->len = 0;
	while (*s && out->len < SSID_LEN) {
		int c = (unsigned char)*s++;

		if (c == '\\' && *s) {
			c = (unsigned char)*s++;
			if (c == 'n')
				c = '\n';
			else if (c == 'r')
				c = '\r';
			else if (c == 't')
				c = '\t';
			else if (c == 'e')
				c = 27;
			else if (c == 'x' && hexval(s[0]) >= 0 &&
			    hexval(s[1]) >= 0) {
				c = hexval(s[0]) << 4 | hexval(s[1]);
				s += 2;
			}
		}
		out->b[out->len++] = (unsigned char)c;
	}
}

static int same(const struct ssid *a, const struct ssid *b)
{
	return a->len == b->len && memcmp(a->b, b->b, a->len) == 0;
}

/* Bytes of a valid UTF-8 character that is safe to print, 0 if not. */
static size_t utf8(const unsigned char *p, size_t left)
{
	size_t n, i;

	if (p[0] < 0x80)
		return p[0] >= 32 && p[0] != 127;
	n = p[0] >= 0xc2 && p[0] <= 0xdf ? 2 : (p[0] & 0xf0) == 0xe0 ? 3 :
		p[0] >= 0xf0 && p[0] <= 0xf4 ? 4 : 0;
	if (!n || n > left)
		return 0;
	for (i = 1; i < n; i++)
		if ((p[i] & 0xc0) != 0x80)
			return 0;
	/* U+0080-U+009F are control characters too. */
	if (p[0] == 0xc2 && p[1] < 0xa0)
		return 0;
	return n;
}

/* Anyone can broadcast any name: never let one drive the terminal. */
static int print_ssid(const struct ssid *s)
{
	size_t i = 0, n;
	int width = 0;

	while (i < s->len) {
		n = utf8(s->b + i, s->len - i);
		if (n)
			fwrite(s->b + i, 1, n, stdout);
		else
			putchar('?');
		i += n ? n : 1;
		width++;
	}
	return width;
}

/* Copy the value of a "key=value" line. */
static int field(const char *text, const char *key, char *out, size_t len)
{
	size_t k = strlen(key), n;
	const char *p = text;

	while (p) {
		if (strncmp(p, key, k) == 0 && p[k] == '=') {
			p += k + 1;
			n = strcspn(p, "\n");
			if (n >= len)
				n = len - 1;
			memcpy(out, p, n);
			out[n] = 0;
			return 1;
		}
		p = strchr(p, '\n');
		if (p)
			p++;
	}
	out[0] = 0;
	return 0;
}

/* "id \t ssid \t bssid \t flags", in pages when there are many. */
static int list_known(int fd, struct known *k)
{
	char r[REPLY], *line, *save, *f[4];
	int n = 0, last = -1, before, i;

	do {
		before = n;
		if ((last < 0 ? ctl(fd, r, "LIST_NETWORKS") :
		    ctl(fd, r, "LIST_NETWORKS LAST_ID=%d", last)) < 0)
			break;
		for (line = strtok_r(r, "\n", &save); line && n < MAX_KNOWN;
		    line = strtok_r(NULL, "\n", &save)) {
			for (i = 0; i < 4; i++)
				f[i] = strsep(&line, "\t");
			if (!f[3] || f[0][0] < '0' || f[0][0] > '9')
				continue;
			k[n].id = atoi(f[0]);
			if (k[n].id <= last)
				continue;
			last = k[n].id;
			decode(f[1], &k[n].ssid);
			k[n].current = !!strstr(f[3], "[CURRENT]");
			k[n].disabled = !!strstr(f[3], "[DISABLED]");
			n++;
		}
	} while (n > before && n < MAX_KNOWN);
	return n;
}

static int by_level(const void *a, const void *b)
{
	const struct ap *x = a, *y = b;

	return (y->level > x->level) - (y->level < x->level);
}

/* One by one: SCAN_RESULTS is cut short in places with many networks. */
static int list_aps(int fd, struct ap *aps)
{
	char r[REPLY], v[256];
	int n = 0, i, id = -1, next, guard;
	struct ap a;

	for (guard = 0; guard < 2000; guard++) {
		/* The mask asks for id, freq, level, flags and ssid. */
		if ((id < 0 ? ctl(fd, r, "BSS FIRST MASK=0x1885") :
		    ctl(fd, r, "BSS NEXT-%d MASK=0x1885", id)) < 0 ||
		    !field(r, "id", v, sizeof(v)))
			break;
		next = atoi(v);
		if (next == id)
			break;
		id = next;
		field(r, "level", v, sizeof(v));
		a.level = atoi(v);
		field(r, "freq", v, sizeof(v));
		a.freq = atoi(v);
		field(r, "flags", a.flags, sizeof(a.flags));
		field(r, "ssid", v, sizeof(v));
		decode(v, &a.ssid);
		if (!a.ssid.len || !a.ssid.b[0])
			continue;       /* hidden */
		for (i = 0; i < n && !same(&aps[i].ssid, &a.ssid); i++)
			;
		if (i == n && n < MAX_AP)
			aps[n++] = a;
		else if (i < n && a.level > aps[i].level)
			aps[i] = a;
	}
	qsort(aps, (size_t)n, sizeof(*aps), by_level);
	return n;
}

static void scan(const char *ifn, int fd)
{
	char r[REPLY];
	time_t end = now() + SCAN_WAIT;

	if (ctl(fd, r, "ATTACH") < 0 || strncmp(r, "OK", 2) != 0)
		die("wpa_supplicant does not answer on %s", ifn);
	/* If it answers busy, a scan is already going on: wait for that. */
	if (send(fd, "SCAN", 4, 0) < 0)
		die("cannot scan: %s", strerror(errno));
	while (now() < end)
		if (ctl_read(fd, r, sizeof(r), 1000) >= 0 &&
		    (event(r, "CTRL-EVENT-SCAN-FAILED") ||
		     event(r, "CTRL-EVENT-SCAN-RESULTS")))
			break;
	close(fd);
}

static const char *security(const struct ap *a)
{
	if (strstr(a->flags, "EAP"))
		return "enterprise";
	if (strstr(a->flags, "PSK"))
		return strstr(a->flags, "SAE") ? "WPA2/WPA3" :
			strstr(a->flags, "WPA2") ? "WPA2" : "WPA";
	if (strstr(a->flags, "SAE"))
		return "WPA3";
	if (strstr(a->flags, "WEP"))
		return "WEP";
	if (strstr(a->flags, "OWE"))
		return strstr(a->flags, "OWE-TRANS") ? "open" : "OWE";
	return "open";
}

/* Start wpa_supplicant and the script that calls dhcp, if needed. */
static void start_wifi(const char *ifn)
{
	char pidf[300], clif[300], r[REPLY];
	const char *wpa[] = { WPA, "-B", "-q", "-i", ifn, "-c", WPA_CONF, "-P",
		pidf, NULL };
	const char *cli[] = { WPA_CLI, "-B", "-p", WPA_DIR, "-i", ifn, "-P",
		clif, "-a", ACTION, NULL };
	int fd, i;

	mkdir(RUN_DIR, 0755);
	snprintf(pidf, sizeof(pidf), RUN_DIR "/%s.wpa.pid", ifn);
	snprintf(clif, sizeof(clif), RUN_DIR "/%s.cli.pid", ifn);

	/* Passwords live in this file: only root may read it. */
	fd = open(WPA_CONF, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd >= 0) {
		static const char conf[] = "ctrl_interface=" WPA_DIR "\n"
			"update_config=1\n";

		if (write(fd, conf, sizeof(conf) - 1) < 0)
			die(WPA_CONF ": %s", strerror(errno));
		close(fd);
	}

	fd = ctl_open(ifn);
	if (fd < 0 || ctl(fd, r, "PING") < 0) {
		mode_t old = umask(077);

		if (run(wpa) != 0)
			die("wpa_supplicant did not start on %s", ifn);
		umask(old);
		if (fd >= 0)
			close(fd);
		for (i = 0; (fd = ctl_open(ifn)) < 0 && i < 30; i++)
			usleep(100000);
		if (fd < 0)
			die("no control socket in " WPA_DIR ": does " WPA_CONF
				" say ctrl_interface=" WPA_DIR "?");
	}
	if (!pid_of(clif, "wpa_cli") && run(cli) != 0)
		die("wpa_cli did not start on %s", ifn);
	/* It may have joined before wpa_cli was there to notice. */
	if (ctl(fd, r, "STATUS") == 0 && strstr(r, "wpa_state=COMPLETED"))
		start_dhcp(ifn);
	close(fd);
}

/* ---- up and down ---------------------------------------------------- */

static void up(const char *ifn)
{
	if (is_wifi(ifn)) {
		if (access(WPA, X_OK) != 0)
			die("wifi needs wpa_supplicant");
		start_wifi(ifn);
	} else {
		start_dhcp(ifn);
	}
}

static void down(const char *ifn)
{
	char path[300];

	/* wpa_cli first, or it would start dhcp again. */
	snprintf(path, sizeof(path), RUN_DIR "/%s.cli.pid", ifn);
	stop_pid(pid_of(path, "wpa_cli"));
	stop_pid(dhcp_pid(ifn));
	snprintf(path, sizeof(path), RUN_DIR "/%s.wpa.pid", ifn);
	stop_pid(pid_of(path, "wpa_supplicant"));
	link_down(ifn);
}

static void up_down(int start, const char *ifn)
{
	char names[MAX_IF][IFNAMSIZ];
	int i, n;

	need_root();
	if (ifn) {
		if (!if_nametoindex(ifn))
			die("no interface %s", ifn);
		if (start)
			up(ifn);
		else
			down(ifn);
		return;
	}
	n = list_ifs(names);
	for (i = 0; i < n; i++) {
		if (!start)
			down(names[i]);
		else if (is_static(names[i]))
			printf("%s: fixed address in " STATIC_DIR
				", left alone\n", names[i]);
		else if (!is_wifi(names[i]) || access(WPA, X_OK) == 0)
			up(names[i]);
	}
}

/* ---- status --------------------------------------------------------- */

static void status(void)
{
	char names[MAX_IF][IFNAMSIZ], r[REPLY], v[256];
	int i, n = list_ifs(names), wifi, fd;
	struct ssid s;

	for (wifi = 0; wifi < 2; wifi++)
		for (i = 0; i < n; i++) {
			if (is_wifi(names[i]) != wifi ||
			    (wifi && access(WPA, X_OK) != 0))
				continue;
			printf("%-9s %-10s", wifi ? "Wi-Fi" : "Ethernet",
				names[i]);
			if (!(link_flags(names[i]) & IFF_UP)) {
				puts("  off");
				continue;
			}
			if (!(link_flags(names[i]) & IFF_RUNNING)) {
				puts(wifi ? "  not connected" : "  no cable");
				continue;
			}
			/* The name of the network is only for root. */
			if (wifi && geteuid() == 0 &&
			    (fd = ctl_open(names[i])) >= 0) {
				if (ctl(fd, r, "STATUS") == 0 &&
				    field(r, "ssid", v, sizeof(v))) {
					decode(v, &s);
					printf("  ");
					print_ssid(&s);
				}
				close(fd);
			}
			if (!addresses(names[i], 1))
				puts("  no address");
			else
				puts(dhcp_pid(names[i]) ? "" : "  (fixed)");
		}
}

/* ---- wifi commands -------------------------------------------------- */

static int open_wifi(char *ifn)
{
	char names[MAX_IF][IFNAMSIZ];
	int i, n = list_ifs(names), fd;

	need_root();
	if (access(WPA, X_OK) != 0)
		die("wifi needs wpa_supplicant");
	for (i = 0; i < n && !is_wifi(names[i]); i++)
		;
	if (i == n)
		die("no wifi card");
	strcpy(ifn, names[i]);
	start_wifi(ifn);
	fd = ctl_open(ifn);
	if (fd < 0)
		die("wpa_supplicant does not answer on %s", ifn);
	return fd;
}

static void wifi_scan(void)
{
	static struct ap aps[MAX_AP];
	static struct known known[MAX_KNOWN];
	char ifn[IFNAMSIZ];
	int fd = open_wifi(ifn), n, k, i, j, w;

	scan(ifn, fd);
	if ((fd = ctl_open(ifn)) < 0)
		die("wpa_supplicant does not answer on %s", ifn);
	n = list_aps(fd, aps);
	k = list_known(fd, known);
	close(fd);
	for (i = 0; i < n; i++) {
		const char *mark = " ";

		for (j = 0; j < k; j++)
			if (same(&known[j].ssid, &aps[i].ssid))
				mark = known[j].current ? "*" : "+";
		/* -50 dBm or better is full, -90 is nothing. */
		w = (aps[i].level + 100) / 10;
		w = w < 0 ? 0 : w > 4 ? 4 : w;
		printf("%s %-4.*s %3s  ", mark, w, "####",
			aps[i].freq > 5900 ? "6" : aps[i].freq > 4000 ? "5" :
			"2.4");
		for (w = print_ssid(&aps[i].ssid); w < 33; w++)
			putchar(' ');
		puts(security(&aps[i]));
	}
	if (!n)
		puts("no networks found");
}

static void wifi_list(void)
{
	static struct known known[MAX_KNOWN];
	char ifn[IFNAMSIZ];
	int fd = open_wifi(ifn), n = list_known(fd, known), i;

	close(fd);
	for (i = 0; i < n; i++) {
		printf("%s ", known[i].current ? "*" : " ");
		print_ssid(&known[i].ssid);
		putchar('\n');
	}
	if (!n)
		puts("no known networks");
}

static void get_ssid(const char *arg, struct ssid *s)
{
	s->len = strlen(arg);
	if (!s->len || s->len > SSID_LEN)
		die("a network name has 1 to 32 bytes");
	memcpy(s->b, arg, s->len);
}

static void save(int fd)
{
	char r[REPLY];

	if (ctl(fd, r, "SAVE_CONFIG") < 0 || strncmp(r, "OK", 2) != 0)
		fprintf(stderr, "net: not saved, it will be lost on reboot: "
			"add update_config=1 to " WPA_CONF "\n");
}

static void wifi_forget(const char *name)
{
	static struct known known[MAX_KNOWN];
	char ifn[IFNAMSIZ];
	struct ssid s;
	int fd, n, i, found = 0;

	get_ssid(name, &s);
	fd = open_wifi(ifn);
	n = list_known(fd, known);
	for (i = 0; i < n; i++)
		if (same(&known[i].ssid, &s) &&
		    ctl_ok(fd, "REMOVE_NETWORK", known[i].id))
			found = 1;
	if (!found)
		die("not a known network");
	save(fd);
	close(fd);
}

static struct termios term_old;

static void term_restore(int sig)
{
	tcsetattr(0, TCSAFLUSH, &term_old);
	if (sig) {
		cleanup();
		_exit(130);
	}
}

/* Ask with the echo off; from a pipe, just read the line. */
static void get_password(char *buf, size_t len)
{
	int tty = isatty(0);
	size_t i;

	if (tty) {
		struct termios t;

		tcgetattr(0, &term_old);
		signal(SIGINT, term_restore);
		t = term_old;
		t.c_lflag &= ~(tcflag_t)ECHO;
		tcsetattr(0, TCSAFLUSH, &t);
		fprintf(stderr, "Password: ");
	}
	if (!fgets(buf, (int)len, stdin))
		buf[0] = 0;
	if (tty) {
		term_restore(0);
		signal(SIGINT, SIG_DFL);
		fputc('\n', stderr);
	}
	buf[strcspn(buf, "\n")] = 0;
	for (i = 0; buf[i]; i++)
		if ((unsigned char)buf[i] < 32 || (unsigned char)buf[i] > 126)
			die("the password has characters WPA does not allow");
	if (i < 8 || i > 64 || (i == 64 && strspn(buf,
	    "0123456789abcdefABCDEF") != 64))
		die("a WPA password has 8 to 63 characters");
}

/* Returns the id of the new network, not yet enabled. */
static int add_network(int fd, const struct ssid *s, const struct ap *a)
{
	char r[REPLY], hex[2 * SSID_LEN + 1], pass[80] = "";
	const char *sec = a ? security(a) : "WPA2", *mgmt = "WPA-PSK";
	int id, sae, ok;
	size_t i;

	if (ctl(fd, r, "GET_CAPABILITY key_mgmt") < 0)
		r[0] = 0;
	sae = !!strstr(r, "SAE");
	if (!strcmp(sec, "enterprise") || !strcmp(sec, "WEP") ||
	    !strcmp(sec, "OWE"))
		die("%s networks are not supported", sec);
	if (!strcmp(sec, "WPA3") && !sae)
		die("this network only takes WPA3 and wpa_supplicant was "
			"built without it (CONFIG_SAE)");
	if (!strcmp(sec, "WPA3"))
		mgmt = "SAE";
	else if (!strcmp(sec, "WPA2/WPA3") && sae)
		mgmt = "WPA-PSK SAE";
	else if (!strcmp(sec, "open"))
		mgmt = "NONE";
	if (strcmp(mgmt, "NONE") != 0)
		get_password(pass, sizeof(pass));
	/* Newer access points may only take the hash-to-element way. */
	if (strstr(mgmt, "SAE") &&
	    (ctl(fd, r, "SET sae_pwe 2") < 0 || strncmp(r, "OK", 2) != 0))
		fprintf(stderr, "net: cannot set sae_pwe\n");

	if (ctl(fd, r, "ADD_NETWORK") < 0 || r[0] < '0' || r[0] > '9')
		die("wpa_supplicant cannot add a network");
	id = atoi(r);
	/* As hex, any name is safe. */
	for (i = 0; i < s->len; i++)
		sprintf(hex + 2 * i, "%02x", s->b[i]);
	ok = ctl(fd, r, "SET_NETWORK %d ssid %s", id, hex) == 0 &&
		!strncmp(r, "OK", 2) &&
		ctl(fd, r, "SET_NETWORK %d key_mgmt %s", id, mgmt) == 0 &&
		!strncmp(r, "OK", 2);
	if (ok && strstr(mgmt, "SAE"))
		ok = ctl(fd, r, "SET_NETWORK %d ieee80211w %d", id,
			strcmp(mgmt, "SAE") ? 1 : 2) == 0 &&
			!strncmp(r, "OK", 2);
	if (ok && pass[0])
		ok = ctl(fd, r, strlen(pass) == 64 ?
			"SET_NETWORK %d psk %s" : "SET_NETWORK %d psk \"%s\"",
			id, pass) == 0 && !strncmp(r, "OK", 2);
	if (ok && !a)           /* not in the scan: maybe hidden */
		ok = ctl(fd, r, "SET_NETWORK %d scan_ssid 1", id) == 0 &&
			!strncmp(r, "OK", 2);
	explicit_bzero(pass, sizeof(pass));
	if (!ok) {
		ctl_ok(fd, "REMOVE_NETWORK", id);
		die("wpa_supplicant did not accept the network");
	}
	return id;
}

/* Wait on the event socket. Returns NULL when joined, else the reason. */
static const char *wait_join(int ev, int id)
{
	char r[REPLY], tag[32], tag2[32];
	time_t end = now() + JOIN_WAIT;
	int missing = 0;

	snprintf(tag, sizeof(tag), "[id=%d ", id);
	snprintf(tag2, sizeof(tag2), " id=%d ", id);
	while (now() < end) {
		if (interrupted)
			return "interrupted";
		if (ctl_read(ev, r, sizeof(r), 1000) < 0)
			continue;
		if (event(r, "CTRL-EVENT-CONNECTED") && strstr(r, tag))
			return NULL;
		if (event(r, "CTRL-EVENT-SSID-TEMP-DISABLED") &&
		    strstr(r, tag2)) {
			if (strstr(r, "WRONG_KEY"))
				return "wrong password";
			if (strstr(r, "AUTH_FAILED") ||
			    strstr(r, "CONN_FAILED"))
				return "the network refused the connection: "
					"wrong password?";
		}
		if (event(r, "CTRL-EVENT-NETWORK-NOT-FOUND") && ++missing > 2)
			return "network not found";
		if (event(r, "CTRL-EVENT-TERMINATING"))
			return "wpa_supplicant stopped";
	}
	return missing ? "network not found" : "no answer from the network";
}

static void wifi_connect(const char *name)
{
	static struct ap aps[MAX_AP];
	static struct known known[MAX_KNOWN];
	char ifn[IFNAMSIZ], r[REPLY], evpath[sizeof(ctl_path)];
	int fd, ev, n, k, i, id = -1, fresh = 0, before = -1;
	struct ap *a = NULL;
	const char *why;
	struct ssid s;
	time_t end;

	get_ssid(name, &s);
	fd = open_wifi(ifn);
	k = list_known(fd, known);
	for (i = 0; i < k; i++) {
		if (known[i].current)
			before = known[i].id;
		if (id < 0 && same(&known[i].ssid, &s))
			id = known[i].id;
	}
	if (id >= 0 && id == before && ctl(fd, r, "STATUS") == 0 &&
	    strstr(r, "wpa_state=COMPLETED")) {
		start_dhcp(ifn);
		printf("already connected");
		addresses(ifn, 1);
		putchar('\n');
		return;
	}
	if (id < 0) {
		scan(ifn, fd);
		if ((fd = ctl_open(ifn)) < 0)
			die("wpa_supplicant does not answer on %s", ifn);
		n = list_aps(fd, aps);
		for (i = 0; i < n && !a; i++)
			if (same(&aps[i].ssid, &s))
				a = &aps[i];
		id = add_network(fd, &s, a);
		fresh = 1;
	}

	/* A second socket for the events, so replies do not mix with them. */
	strcpy(evpath, ctl_path);
	ctl_path[0] = 0;
	ev = ctl_open(ifn);
	if (ev < 0 || ctl(ev, r, "ATTACH") < 0) {
		unlink(evpath);
		die("wpa_supplicant does not answer on %s", ifn);
	}

	/*
	 * Selecting a network disables all the others: whatever happens,
	 * enable again the ones that were, before anything is saved.
	 */
	signal(SIGINT, on_int);
	if (ctl_ok(fd, "SELECT_NETWORK", id))
		why = wait_join(ev, id);
	else
		why = "wpa_supplicant did not select it";
	close(ev);
	if (why && fresh)
		ctl_ok(fd, "REMOVE_NETWORK", id);
	if (why && before >= 0)
		ctl_ok(fd, "SELECT_NETWORK", before);
	for (i = 0; i < k; i++)
		if (!known[i].disabled)
			ctl_ok(fd, "ENABLE_NETWORK", known[i].id);
		else if (known[i].id != id || why)
			ctl_ok(fd, "DISABLE_NETWORK", known[i].id);
	if (!why)
		save(fd);
	close(fd);
	unlink(evpath);
	if (why)
		die("%s", why);

	/* The action script starts dhcp; show the address when it is in. */
	usleep(300000);
	for (end = now() + ADDR_WAIT; !interrupted && now() < end && !addresses(ifn, 0); )
		usleep(200000);
	printf("connected");
	if (!addresses(ifn, 1))
		printf(", but there is no address yet");
	putchar('\n');
}

static void usage(void)
{
	fputs("usage: net                      show the network\n"
		"       net up|down [interface]  start or stop it\n"
		"       net wifi scan            networks in range\n"
		"       net wifi list            known networks\n"
		"       net wifi connect name    join, and remember it\n"
		"       net wifi forget name\n", stderr);
	exit(1);
}

int main(int argc, char *argv[])
{
	const char *cmd = argc > 1 ? argv[1] : "";

	atexit(cleanup);
	if (argc == 1)
		status();
	else if (!strcmp(cmd, "up") && argc <= 3)
		up_down(1, argv[2]);
	else if (!strcmp(cmd, "down") && argc <= 3)
		up_down(0, argv[2]);
	else if (!strcmp(cmd, "wifi") && argc == 3 && !strcmp(argv[2], "scan"))
		wifi_scan();
	else if (!strcmp(cmd, "wifi") && argc == 3 && !strcmp(argv[2], "list"))
		wifi_list();
	else if (!strcmp(cmd, "wifi") && argc == 4 &&
	    !strcmp(argv[2], "connect"))
		wifi_connect(argv[3]);
	else if (!strcmp(cmd, "wifi") && argc == 4 &&
	    !strcmp(argv[2], "forget"))
		wifi_forget(argv[3]);
	else
		usage();
	return 0;
}
