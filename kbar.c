/*
 * kbar - what the Sway bar of Kosmos shows: the time in the middle of the
 * screen and, on the right, network, volume, battery and two buttons,
 * reboot and poweroff.
 *
 * Writes the swaybar protocol (JSON, see swaybar-protocol(7)) to its
 * output. It sleeps until something happens: the minute changes, the
 * kernel tells of the network or of the charger, or SIGUSR1 comes, which
 * the volume keys send:
 *
 *   wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%+ && pkill -USR1 -x kbar
 *
 * swaybar tells of the clicks on its input. A button asks in a swaynag
 * before it does anything.
 *
 * The protocol cannot centre a block, so the time is made wide enough to
 * end up in the middle. The width of the screen is asked to sway, and
 * the rest follows from the font of Kosmos and the sizes of swaybar.
 *
 * A low battery turns yellow at 15 %. At 7 % swaynag also says so over
 * the windows, because a full screen one hides the bar.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <linux/rtnetlink.h>
#include <locale.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS
#define SYS "/sys"
#endif
#define SUPPLY SYS "/class/power_supply"
#define NET    SYS "/class/net"

#define LOW  15 /* %: yellow in the bar */
#define VERY 7  /* %: a strip over the windows */

#define WARN_BG "#FFFF55" /* the yellow and black of the logo */
#define WARN_FG "#000000"

/* Sizes in the pixels of swaybar. */
#define CELL 8 /* one character of IBM VGA 8x16 */
#define GAP  9 /* between two blocks */
#define EDGE 3 /* after the last one */

static pid_t nag;      /* the swaynag of the battery, if any */
static pid_t question; /* the swaynag of a button, if any */

/* ---- Files ---------------------------------------------------------- */

static int read_str(const char *dir, const char *name, const char *file,
		    char *buf, size_t size)
{
	char path[600];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s/%s", dir, name, file);
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (!fgets(buf, (int)size, f))
		buf[0] = '\0';
	fclose(f);
	buf[strcspn(buf, "\n")] = '\0';
	return 0;
}

/* ---- Output --------------------------------------------------------- */

/* Length of the UTF-8 character at s, or 0 if it is not one. */
static int utf8_len(const unsigned char *s)
{
	int n = *s < 0x80 ? 1 : *s >= 0xc2 && *s < 0xe0 ? 2 :
		*s >= 0xe0 && *s < 0xf0 ? 3 : *s >= 0xf0 && *s < 0xf5 ? 4 : 0;
	int i;

	for (i = 1; i < n; i++)
		if ((s[i] & 0xc0) != 0x80)
			return 0;
	return n;
}

struct block {
	const char *name;
	char text[128];
	int warn;
};

static struct block blocks[8];
static int nblocks;

static void add(const char *name, const char *text, int warn)
{
	struct block *b = &blocks[nblocks++];

	b->name = name;
	b->warn = warn;
	snprintf(b->text, sizeof(b->text), "%s", text);
}

/* How wide swaybar draws a text. */
static int width(const char *text)
{
	const unsigned char *s = (const unsigned char *)text;
	int cells = 0;

	while (*s) {
		int n = utf8_len(s);

		s += n ? n : 1;
		cells++;
	}
	return cells * CELL;
}

/* A wifi may be called anything: what is not clean text becomes "?". */
static void print_text(const char *text)
{
	const unsigned char *s = (const unsigned char *)text;

	while (*s) {
		int n = utf8_len(s);

		if (n == 0 || *s < 0x20 || *s == 0x7f) {
			putchar('?');
			s++;
			continue;
		}
		if (*s == '"' || *s == '\\')
			putchar('\\');
		fwrite(s, 1, (size_t)n, stdout);
		s += n;
	}
}

/* ---- The screen ----------------------------------------------------- */

/* The width of the first screen in use, as sway tells it, or 0. */
static int screen_width(void)
{
	/* The magic, no payload, message 3: GET_OUTPUTS. */
	static const char get[14] = { 'i', '3', '-', 'i', 'p', 'c',
				      0, 0, 0, 0, 3 };
	const char *path = getenv("SWAYSOCK");
	struct timeval wait = { 1, 0 };
	struct sockaddr_un a;
	char reply[16384], *p;
	size_t got = 0, want = sizeof(get);
	uint32_t len;
	ssize_t n;
	int fd;

	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	if (!path || strlen(path) >= sizeof(a.sun_path))
		return 0;
	strcpy(a.sun_path, path);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return 0;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0 &&
	    send(fd, get, sizeof(get), MSG_NOSIGNAL) == sizeof(get)) {
		/* First the 14 bytes of the header, then what it says. */
		while (got < want &&
		       (n = recv(fd, reply + got, want - got, 0)) > 0) {
			got += (size_t)n;
			if (got == sizeof(get) && want == sizeof(get)) {
				memcpy(&len, reply + 6, sizeof(len));
				want += len < sizeof(reply) - 15 ?
					len : sizeof(reply) - 15;
			}
		}
	}
	close(fd);
	reply[got] = '\0';
	if (got <= sizeof(get))
		return 0;
	p = strstr(reply + sizeof(get), "\"rect\"");
	if (p)
		p = strstr(p, "\"width\": ");
	return p ? atoi(p + 9) : 0;
}

/* ---- Wifi name ------------------------------------------------------ */

struct msg {
	struct nlmsghdr h;
	struct genlmsghdr g;
	char attrs[64];
};

static void add_attr(struct msg *m, int type, const void *data, size_t len)
{
	struct nlattr *a = (struct nlattr *)((char *)m + NLMSG_ALIGN(m->h.nlmsg_len));

	a->nla_type = (uint16_t)type;
	a->nla_len = (uint16_t)(NLA_HDRLEN + len);
	memcpy((char *)a + NLA_HDRLEN, data, len);
	m->h.nlmsg_len = NLMSG_ALIGN(m->h.nlmsg_len) + NLA_ALIGN(a->nla_len);
}

/*
 * Ask a generic netlink family something with one attribute, and copy
 * the attribute "want" of the answer. Returns its length or -1.
 */
static int ask(int fd, int family, int cmd, int type, const void *data,
	       size_t len, int want, void *out, size_t size)
{
	struct msg m;
	union {
		struct nlmsghdr h;
		char bytes[8192];
	} r;
	struct nlattr *a;
	ssize_t n;
	char *p, *end;

	memset(&m, 0, sizeof(m));
	m.h.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
	m.h.nlmsg_type = (uint16_t)family;
	m.h.nlmsg_flags = NLM_F_REQUEST;
	m.g.cmd = (uint8_t)cmd;
	m.g.version = 1;
	add_attr(&m, type, data, len);
	if (send(fd, &m, m.h.nlmsg_len, 0) < 0)
		return -1;
	n = recv(fd, &r, sizeof(r), 0);
	if (n < (ssize_t)NLMSG_LENGTH(GENL_HDRLEN) ||
	    !NLMSG_OK(&r.h, (size_t)n) || r.h.nlmsg_type == NLMSG_ERROR)
		return -1;
	p = (char *)NLMSG_DATA(&r.h) + GENL_HDRLEN;
	end = (char *)&r + r.h.nlmsg_len;
	while (p + NLA_HDRLEN <= end) {
		size_t alen;

		a = (struct nlattr *)p;
		if (a->nla_len < NLA_HDRLEN || p + a->nla_len > end)
			break;
		alen = a->nla_len - (size_t)NLA_HDRLEN;
		if ((a->nla_type & NLA_TYPE_MASK) == want && alen <= size) {
			memcpy(out, p + NLA_HDRLEN, alen);
			return (int)alen;
		}
		p += NLA_ALIGN(a->nla_len);
	}
	return -1;
}

/* The name of the network an interface is on. */
static int ssid(const char *ifname, char *buf, size_t size)
{
	struct timeval wait = { 1, 0 };
	uint32_t index = if_nametoindex(ifname);
	uint16_t family;
	int fd, n = -1;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
	if (ask(fd, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, CTRL_ATTR_FAMILY_NAME,
		NL80211_GENL_NAME, sizeof(NL80211_GENL_NAME),
		CTRL_ATTR_FAMILY_ID, &family, sizeof(family)) == sizeof(family))
		n = ask(fd, family, NL80211_CMD_GET_INTERFACE,
			NL80211_ATTR_IFINDEX, &index, sizeof(index),
			NL80211_ATTR_SSID, buf, size - 1);
	close(fd);
	if (n > 0)
		buf[n] = '\0';
	return n > 0 ? 0 : -1;
}

/* ---- The blocks ----------------------------------------------------- */

static void show_net(void)
{
	char state[32], name[64], text[128] = "";
	struct dirent *e;
	DIR *d = opendir(NET);
	int cable = 0;

	while (d && !cable && (e = readdir(d))) {
		char path[600];
		int wifi;

		/* "device" leaves out lo, bridges, tunnels... */
		snprintf(path, sizeof(path), NET "/%s/device", e->d_name);
		if (e->d_name[0] == '.' || access(path, F_OK) < 0 ||
		    read_str(NET, e->d_name, "operstate", state,
			     sizeof(state)) < 0 || strcmp(state, "up") != 0)
			continue;
		snprintf(path, sizeof(path), NET "/%s/phy80211", e->d_name);
		wifi = access(path, F_OK) == 0;
		if (!wifi) {
			snprintf(text, sizeof(text), "cable");
			cable = 1; /* the cable goes first */
		} else if (ssid(e->d_name, name, sizeof(name)) == 0) {
			snprintf(text, sizeof(text), "wifi %s", name);
		} else {
			snprintf(text, sizeof(text), "wifi");
		}
	}
	if (d)
		closedir(d);
	add("net", *text ? text : "no network", 0);
}

static void show_volume(void)
{
	char line[128] = "", text[32];
	double vol;
	FILE *p = popen("exec wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null",
			"r");

	if (p) {
		if (!fgets(line, sizeof(line), p))
			line[0] = '\0';
		pclose(p);
	}
	/* wpctl always writes the point, whatever the locale. */
	if (sscanf(line, "Volume: %lf", &vol) != 1)
		return;
	if (strstr(line, "MUTED"))
		snprintf(text, sizeof(text), "vol off");
	else
		snprintf(text, sizeof(text), "vol %d%%", (int)(vol * 100 + 0.5));
	add("volume", text, 0);
}

/*
 * A swaynag over the windows, at the "top" or "bottom" of the screen, with
 * a button that runs "action" or without.
 */
static pid_t strip(const char *edge, const char *text, const char *button,
		   const char *action)
{
	pid_t pid = fork();

	if (pid == 0) {
		sigset_t none;
		int null = open("/dev/null", O_RDONLY);

		/* Our input and output belong to swaybar. */
		dup2(null, STDIN_FILENO);
		dup2(STDERR_FILENO, STDOUT_FILENO);
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		/* A NULL button ends the list there. */
		execlp("swaynag", "swaynag", "--layer", "overlay", "--edge",
		       edge, "-t", "warning", "-m", text,
		       button ? "-B" : (char *)NULL, button, action,
		       (char *)NULL);
		_exit(127);
	}
	return pid;
}

static void warn_strip(int pct)
{
	char text[64];

	if (pct < 0) {
		if (nag > 0)
			kill(nag, SIGTERM);
		return;
	}
	if (nag > 0)
		return;
	snprintf(text, sizeof(text), "Battery at %d%%: plug in the charger", pct);
	nag = strip("top", text, NULL, NULL);
}

static void show_battery(void)
{
	static int warned; /* closing the strip does not bring it back */
	char buf[64], text[64];
	struct dirent *e;
	DIR *d = opendir(SUPPLY);
	int sum = 0, n = 0, draining = 0, pct;

	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.' ||
		    read_str(SUPPLY, e->d_name, "type", buf, sizeof(buf)) < 0 ||
		    strcmp(buf, "Battery") != 0)
			continue;
		/* Not the battery of a mouse. */
		if (read_str(SUPPLY, e->d_name, "scope", buf, sizeof(buf)) == 0 &&
		    strcmp(buf, "Device") == 0)
			continue;
		if (read_str(SUPPLY, e->d_name, "capacity", buf, sizeof(buf)) < 0)
			continue;
		sum += atoi(buf);
		n++;
		if (read_str(SUPPLY, e->d_name, "status", buf, sizeof(buf)) == 0 &&
		    strcmp(buf, "Discharging") == 0)
			draining = 1;
	}
	if (d)
		closedir(d);
	if (n == 0)
		return;
	pct = sum / n;
	snprintf(text, sizeof(text), "bat %d%%%s", pct, draining ? "" : "+");
	add("battery", text, draining && pct <= LOW);

	if (draining && pct <= VERY) {
		if (!warned)
			warn_strip(pct);
		warned = 1;
	} else if (warned) {
		warn_strip(-1);
		warned = 0;
	}
}

static void show_time(void)
{
	time_t t = time(NULL);
	char text[64];

	if (strftime(text, sizeof(text), "%a %d %b  %H:%M", localtime(&t)) == 0)
		text[0] = '\0';
	add("time", text, 0);
}

static void show(void)
{
	int screen = screen_width();
	int right = EDGE, wide = 0, i;

	nblocks = 0;
	show_time(); /* always the first */
	show_net();
	show_volume();
	show_battery();
	add("reboot", "reboot", 0);
	add("poweroff", "poweroff", 0);

	/* What the time takes to have its middle in the middle. */
	for (i = 1; i < nblocks; i++)
		right += width(blocks[i].text) + (i > 1 ? GAP : 0);
	if (screen > 0)
		wide = (screen + width(blocks[0].text)) / 2 - right - GAP;

	putchar('[');
	for (i = 0; i < nblocks; i++) {
		printf("%s{\"name\":\"%s\",\"full_text\":\"", i ? "," : "",
		       blocks[i].name);
		print_text(blocks[i].text);
		putchar('"');
		if (i == 0) {
			fputs(",\"separator\":false", stdout);
			if (wide > 0)
				printf(",\"align\":\"left\",\"min_width\":%d",
				       wide);
		}
		if (blocks[i].warn)
			fputs(",\"background\":\"" WARN_BG "\",\"color\":\""
			      WARN_FG "\"", stdout);
		putchar('}');
	}
	puts("],");
	if (fflush(stdout) == EOF)
		exit(0); /* the bar is gone */
}

/* ---- Clicks --------------------------------------------------------- */

static void ask_first(const char *text, const char *button, const char *action)
{
	/* One question at a time. */
	if (question > 0) {
		kill(question, SIGTERM);
		waitpid(question, NULL, 0);
	}
	/* Not at the top: its button would be right where the click was. */
	question = strip("bottom", text, button, action);
}

/* A line of swaybar: { "name": "reboot", "button": 1, ... } */
static void click(const char *line)
{
	if (!strstr(line, "\"button\": 1,")) /* not the wheel */
		return;
	if (strstr(line, "\"name\": \"reboot\""))
		ask_first("Reboot? Everything open will be lost.", "Reboot",
			  "doas reboot");
	else if (strstr(line, "\"name\": \"poweroff\""))
		ask_first("Power off? Everything open will be lost.",
			  "Power off", "doas poweroff");
}

static void read_clicks(struct pollfd *p)
{
	static char buf[1024];
	static size_t len;
	ssize_t n = read(p->fd, buf + len, sizeof(buf) - 1 - len);
	char *line = buf, *end;

	if (n <= 0) {
		p->fd = -1; /* no more: stop looking */
		return;
	}
	buf[len + (size_t)n] = '\0';
	while ((end = strchr(line, '\n'))) {
		*end = '\0';
		click(line);
		line = end + 1;
	}
	len = strlen(line);
	memmove(buf, line, len + 1);
	if (len == sizeof(buf) - 1)
		len = 0; /* too long to be a click */
}

/* ---- Waiting -------------------------------------------------------- */

static int netlink(int protocol, unsigned groups)
{
	struct sockaddr_nl a;
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
			protocol);

	memset(&a, 0, sizeof(a));
	a.nl_family = AF_NETLINK;
	a.nl_groups = groups;
	if (fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		close(fd);
		fd = -1;
	}
	return fd; /* poll() ignores -1 */
}

/* Read all there is. Is any of it about "word" (NULL: anything)? */
static int drain(int fd, const char *word)
{
	char buf[8192];
	int found = 0;
	ssize_t n;

	while ((n = recv(fd, buf, sizeof(buf), 0)) > 0 ||
	       (n < 0 && errno == ENOBUFS))
		if (!word || n < 0 || memmem(buf, (size_t)n, word, strlen(word)))
			found = 1;
	return found;
}

/* Go off when the minute changes, or when somebody sets the clock. */
static void next_minute(int fd)
{
	struct itimerspec t;

	memset(&t, 0, sizeof(t));
	t.it_value.tv_sec = (time(NULL) / 60 + 1) * 60;
	timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &t,
			NULL);
}

int main(void)
{
	struct pollfd p[5];
	struct timespec settle = { 0, 200 * 1000 * 1000 };
	sigset_t set;
	int i;

	setlocale(LC_TIME, "");
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	sigaddset(&set, SIGCHLD);
	sigprocmask(SIG_BLOCK, &set, NULL);

	p[0].fd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC | TFD_NONBLOCK);
	p[1].fd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
	p[2].fd = netlink(NETLINK_ROUTE, RTMGRP_LINK);
	p[3].fd = netlink(NETLINK_KOBJECT_UEVENT, 1);
	p[4].fd = STDIN_FILENO;
	for (i = 0; i < 5; i++)
		p[i].events = POLLIN;

	puts("{\"version\":1,\"click_events\":true}\n[");
	for (;;) {
		int news = 0;

		next_minute(p[0].fd);
		show();
		while (!news) {
			struct signalfd_siginfo si;
			uint64_t ticks;

			if (poll(p, 5, -1) < 0) {
				if (errno == EINTR)
					continue;
				return 1;
			}
			if (p[0].revents) {
				/* It fails when the clock was set: news too. */
				if (read(p[0].fd, &ticks, sizeof(ticks)) < 0)
					ticks = 0;
				news = 1;
			}
			while (read(p[1].fd, &si, sizeof(si)) == sizeof(si))
				if (si.ssi_signo == SIGUSR1)
					news = 1;
			if (nag > 0 && waitpid(nag, NULL, WNOHANG) == nag)
				nag = 0;
			if (question > 0 &&
			    waitpid(question, NULL, WNOHANG) == question)
				question = 0;
			if (p[4].revents)
				read_clicks(&p[4]);
			if (p[2].revents) {
				/* They come in bursts. */
				nanosleep(&settle, NULL);
				news |= drain(p[2].fd, NULL);
			}
			if (p[3].revents)
				news |= drain(p[3].fd, "SUBSYSTEM=power_supply");
		}
	}
}
