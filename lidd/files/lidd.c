/*
 * lidd - suspend Kosmos Linux when the lid is closed or nobody uses it.
 *
 * Closed lid: read from the kernel input layer (/dev/input/event*). The
 * check is level-triggered: closing the lid during caffeinate and then
 * pressing Ctrl+C still suspends the machine.
 *
 * Nobody there: no key, mouse or touchpad for as many minutes as
 * /etc/lidd.conf says (idle=10; 0 is never). Playing or recording sound
 * counts as use, so that a film is not cut. idle(8) changes the minutes.
 *
 * Neither happens while someone holds a shared lock on /run/lidd.lock,
 * which is what caffeinate(1) does. Suspending itself, and locking the
 * screen before, is the work of zzz(8).
 *
 * Usage: lidd [-f] [-n]
 *   -f  stay in the foreground (do not become a daemon)
 *   -n  dry run: log "would suspend" instead of suspending
 */

#define _DEFAULT_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#ifndef LOCK_PATH
#define LOCK_PATH  "/run/lidd.lock"
#define PID_PATH   "/run/lidd.pid"
#define CONF_PATH  "/etc/lidd.conf"
#define ZZZ        "/usr/sbin/zzz"
#define INPUT_DIR  "/dev/input"
#define PCM_STATUS "/proc/asound/card*/pcm*/sub*/status"
#endif

#define LID_MS     2000  /* how often to look, with the lid closed */
#define IDLE_MS    10000 /* how often to look for signs of use */
#define GRACE_SEC  5     /* wait after resuming before suspending again */
#define MAX_DEVS   64

#define BITS_PER_LONG (8 * sizeof(long))
#define NLONGS(x) (((x) + BITS_PER_LONG - 1) / BITS_PER_LONG)
#define TEST_BIT(bit, arr) \
	((arr[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)

static volatile sig_atomic_t running = 1;
static int dry_run;

static int devs[MAX_DEVS]; /* what people touch: keyboards, mice... */
static int ndevs;
static int lid_fd = -1;    /* the one with the lid switch, if any */

static void on_signal(int sig)
{
	(void)sig;
	running = 0;
}

/* Seconds that do not count the time spent suspended. */
static time_t now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

/* Open every input device that has a lid switch or keys. */
static void open_devices(void)
{
	unsigned long ev[NLONGS(EV_CNT)], sw[NLONGS(SW_CNT)];
	struct dirent *de;
	char path[300];
	DIR *dir;
	int fd;

	while (ndevs > 0)
		close(devs[--ndevs]);
	if (lid_fd >= 0)
		close(lid_fd);
	lid_fd = -1;

	dir = opendir(INPUT_DIR);
	while (dir && (de = readdir(dir))) {
		if (strncmp(de->d_name, "event", 5) != 0)
			continue;
		snprintf(path, sizeof(path), INPUT_DIR "/%s", de->d_name);
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		memset(ev, 0, sizeof(ev));
		memset(sw, 0, sizeof(sw));
		ioctl(fd, EVIOCGBIT(0, sizeof(ev)), ev);
		ioctl(fd, EVIOCGBIT(EV_SW, sizeof(sw)), sw);
		if (lid_fd < 0 && TEST_BIT(SW_LID, sw))
			lid_fd = fd;
		else if (TEST_BIT(EV_KEY, ev) && ndevs < MAX_DEVS)
			devs[ndevs++] = fd;
		else
			close(fd);
	}
	if (dir)
		closedir(dir);
}

/*
 * Has anybody touched anything since the last call? The events wait in
 * the kernel until then, so a moving mouse never wakes lidd up.
 */
static int touched(void)
{
	struct input_event ev[64];
	int i, used = 0, gone = 0;
	ssize_t n;

	for (i = 0; i < ndevs; i++) {
		while ((n = read(devs[i], ev, sizeof(ev))) > 0) {
			size_t j;

			for (j = 0; j < (size_t)n / sizeof(ev[0]); j++)
				if (ev[j].type == EV_KEY ||
				    ev[j].type == EV_REL ||
				    ev[j].type == EV_ABS)
					used = 1;
		}
		if (n < 0 && errno == ENODEV)
			gone = 1;
	}
	if (gone)
		open_devices();
	return used;
}

/* Is any sound card playing or recording? */
static int sounding(void)
{
	char line[64];
	int yes = 0;
	size_t i;
	glob_t g;
	FILE *f;

	if (glob(PCM_STATUS, 0, NULL, &g) != 0)
		return 0;
	for (i = 0; i < g.gl_pathc && !yes; i++) {
		f = fopen(g.gl_pathv[i], "r");
		if (!f)
			continue;
		if (fgets(line, sizeof(line), f) &&
		    strncmp(line, "state: RUNNING", 14) == 0)
			yes = 1;
		fclose(f);
	}
	globfree(&g);
	return yes;
}

/* 1 if the lid is closed right now, 0 if open or if there is none. */
static int lid_closed(void)
{
	unsigned long sw[NLONGS(SW_CNT)];

	memset(sw, 0, sizeof(sw));
	if (lid_fd < 0 || ioctl(lid_fd, EVIOCGSW(sizeof(sw)), sw) < 0)
		return 0;
	return TEST_BIT(SW_LID, sw) ? 1 : 0;
}

/* 1 if some caffeinate holds the lock, 0 if nobody does. */
static int inhibited(int lock_fd)
{
	if (flock(lock_fd, LOCK_EX | LOCK_NB) == 0) {
		flock(lock_fd, LOCK_UN);
		return 0;
	}
	return 1;
}

/* The minutes in the configuration; read again only when it changes. */
static long idle_minutes(void)
{
	static struct timespec seen;
	static long minutes;
	struct stat st;
	char line[128], *end;
	FILE *f;

	if (stat(CONF_PATH, &st) < 0)
		return 0;
	if (st.st_mtim.tv_sec == seen.tv_sec &&
	    st.st_mtim.tv_nsec == seen.tv_nsec)
		return minutes;
	seen = st.st_mtim;
	minutes = 0;
	f = fopen(CONF_PATH, "r");
	while (f && fgets(line, sizeof(line), f)) {
		if (strncmp(line, "idle=", 5) != 0)
			continue;
		minutes = strtol(line + 5, &end, 10);
		if (end == line + 5 || minutes < 0 || minutes > 1440) {
			syslog(LOG_ERR, "%s: bad idle, taken as 0", CONF_PATH);
			minutes = 0;
		}
	}
	if (f)
		fclose(f);
	if (minutes)
		syslog(LOG_INFO, "suspending after %ld min without use", minutes);
	else
		syslog(LOG_INFO, "not suspending for lack of use");
	return minutes;
}

/* Returns when the machine is awake again. */
static void suspend_now(const char *why)
{
	int status = 0;
	pid_t pid;

	if (dry_run) {
		syslog(LOG_INFO, "%s: would suspend (dry run)", why);
		return;
	}
	syslog(LOG_INFO, "%s: suspending", why);
	pid = fork();
	if (pid == 0) {
		execl(ZZZ, "zzz", (char *)NULL);
		_exit(127);
	}
	while (pid > 0 && waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	if (pid < 0 || status != 0)
		syslog(LOG_ERR, "suspend failed");
	else
		syslog(LOG_INFO, "resumed");
}

static void write_pidfile(void)
{
	FILE *f = fopen(PID_PATH, "w");

	if (f) {
		fprintf(f, "%ld\n", (long)getpid());
		fclose(f);
	}
}

int main(int argc, char *argv[])
{
	struct sigaction sa;
	int foreground = 0, opt, lock_fd, watch_fd, was_inhibited = 0;
	int was_closed = 0;
	time_t last_use, last_resume;

	while ((opt = getopt(argc, argv, "fn")) != -1) {
		if (opt == 'f')
			foreground = 1;
		else if (opt == 'n')
			dry_run = 1;
		else {
			fprintf(stderr, "usage: lidd [-f] [-n]\n");
			return 1;
		}
	}

	if (geteuid() != 0 && !dry_run) {
		fprintf(stderr, "lidd: must run as root\n");
		return 1;
	}

	/* World-readable lock file: anyone may take a shared lock on it. */
	umask(022);
	lock_fd = open(LOCK_PATH, O_RDONLY | O_CREAT | O_CLOEXEC, 0644);
	if (lock_fd < 0) {
		fprintf(stderr, "lidd: cannot create " LOCK_PATH ": %s\n",
			strerror(errno));
		return 1;
	}

	if (!foreground && daemon(0, 0) < 0) {
		perror("lidd: daemon");
		return 1;
	}

	openlog("lidd", LOG_PID | (foreground ? LOG_PERROR : 0), LOG_DAEMON);
	write_pidfile();

	/* Tells of devices plugged later. */
	watch_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	inotify_add_watch(watch_fd, INPUT_DIR, IN_CREATE);
	open_devices();
	syslog(LOG_INFO, "watching %d devices%s", ndevs,
	       lid_fd < 0 ? ", no lid" : " and the lid");

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	last_use = now();
	last_resume = last_use - GRACE_SEC;
	while (running) {
		struct pollfd pfd[2] = {
			{ .fd = watch_fd, .events = POLLIN },
			{ .fd = lid_fd, .events = POLLIN }, /* -1: ignored */
		};
		const char *why = NULL;
		char buf[4096];
		int closed;
		long idle;

		poll(pfd, 2, was_closed ? LID_MS : IDLE_MS);
		if (!running)
			break;
		if (pfd[1].revents) {
			ssize_t n;

			while ((n = read(lid_fd, buf, sizeof(buf))) > 0)
				; /* drain: the state is read below */
			if (n < 0 && errno == ENODEV)
				open_devices();
		}
		if (pfd[0].revents) {
			while (read(watch_fd, buf, sizeof(buf)) > 0)
				;
			open_devices();
			last_use = now();
		}

		closed = lid_closed();
		idle = idle_minutes();
		if (touched() || closed != was_closed || sounding())
			last_use = now();
		was_closed = closed;

		if (closed && now() - last_resume >= GRACE_SEC)
			why = "lid closed";
		else if (idle && now() - last_use >= idle * 60)
			why = "not in use";
		if (inhibited(lock_fd)) {
			if (closed && !was_inhibited)
				syslog(LOG_INFO,
				       "lid closed, caffeinate active: not suspending");
			was_inhibited = closed;
			/* The minutes start when caffeinate ends. */
			last_use = now();
			continue;
		}
		was_inhibited = 0;
		if (!why)
			continue;

		suspend_now(why);
		touched(); /* the key that woke it up */
		last_use = last_resume = now();
	}

	syslog(LOG_INFO, "stopping");
	unlink(PID_PATH);
	return 0;
}
