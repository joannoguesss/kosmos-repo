/*
 * lidd - suspend Kosmos Linux when the laptop lid is closed.
 *
 * Watches the lid switch through the kernel input layer
 * (/dev/input/event*). While the lid is closed, the system is
 * suspended to RAM, unless someone holds a shared lock on
 * /run/lidd.lock (that is what `caffeinate` does).
 *
 * The check is level-triggered: every couple of seconds lidd looks
 * at the lid state, so closing the lid during caffeinate and then
 * pressing Ctrl+C still suspends the machine.
 *
 * Usage: lidd [-f] [-n]
 *   -f  stay in the foreground (do not become a daemon)
 *   -n  dry run: log "would suspend" instead of suspending
 */

#define _DEFAULT_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define LOCK_PATH  "/run/lidd.lock"
#define PID_PATH   "/run/lidd.pid"
#define POWER_PATH "/sys/power/state"
#define INPUT_DIR  "/dev/input"

#define CHECK_MS     2000 /* how often to look at the lid */
#define GRACE_SEC    5    /* wait after resuming before suspending again */

#define BITS_PER_LONG (8 * sizeof(long))
#define NLONGS(x) (((x) + BITS_PER_LONG - 1) / BITS_PER_LONG)
#define TEST_BIT(bit, arr) \
	((arr[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)

static volatile sig_atomic_t running = 1;
static int dry_run;

static void on_signal(int sig)
{
	(void)sig;
	running = 0;
}

/* Find the input device that reports the lid switch. */
static int open_lid_device(char *name, size_t len)
{
	DIR *dir = opendir(INPUT_DIR);
	struct dirent *de;
	unsigned long sw[NLONGS(SW_CNT)];
	char path[300];
	int fd;

	if (!dir)
		return -1;
	while ((de = readdir(dir))) {
		if (strncmp(de->d_name, "event", 5) != 0)
			continue;
		snprintf(path, sizeof(path), INPUT_DIR "/%s", de->d_name);
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		memset(sw, 0, sizeof(sw));
		if (ioctl(fd, EVIOCGBIT(EV_SW, sizeof(sw)), sw) >= 0 &&
		    TEST_BIT(SW_LID, sw)) {
			if (ioctl(fd, EVIOCGNAME(len), name) < 0)
				snprintf(name, len, "%.200s", path);
			closedir(dir);
			return fd;
		}
		close(fd);
	}
	closedir(dir);
	return -1;
}

/* 1 if the lid is closed right now, 0 if open, -1 on error. */
static int lid_closed(int fd)
{
	unsigned long sw[NLONGS(SW_CNT)];

	memset(sw, 0, sizeof(sw));
	if (ioctl(fd, EVIOCGSW(sizeof(sw)), sw) < 0)
		return -1;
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

static void suspend_now(void)
{
	int fd;

	if (dry_run) {
		syslog(LOG_INFO, "lid closed: would suspend (dry run)");
		return;
	}
	syslog(LOG_INFO, "lid closed: suspending");
	sync();
	fd = open(POWER_PATH, O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		syslog(LOG_ERR, "cannot open %s: %s", POWER_PATH,
		       strerror(errno));
		return;
	}
	/* This write blocks until the machine wakes up again. */
	if (write(fd, "mem", 3) < 0)
		syslog(LOG_ERR, "suspend failed: %s", strerror(errno));
	else
		syslog(LOG_INFO, "resumed");
	close(fd);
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
	struct pollfd pfd;
	struct input_event ev;
	char name[256] = "";
	int foreground = 0, opt, lid_fd, lock_fd, was_inhibited = 0;
	time_t last_resume = 0;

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

	lid_fd = open_lid_device(name, sizeof(name));
	if (lid_fd < 0) {
		/* Desktops and VMs have no lid: nothing to watch. */
		fprintf(stderr, "lidd: no lid switch found, nothing to do\n");
		return 0;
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
	syslog(LOG_INFO, "watching lid on %s", name);

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	pfd.fd = lid_fd;
	pfd.events = POLLIN;

	while (running) {
		int closed, inh;

		/* Wake up on a lid event or every CHECK_MS. */
		if (poll(&pfd, 1, CHECK_MS) > 0) {
			while (read(lid_fd, &ev, sizeof(ev)) == sizeof(ev))
				; /* drain: the state is read below */
		}

		closed = lid_closed(lid_fd);
		if (closed != 1)
			continue;
		if (time(NULL) - last_resume < GRACE_SEC)
			continue;

		inh = inhibited(lock_fd);
		if (inh) {
			if (!was_inhibited)
				syslog(LOG_INFO,
				       "lid closed, caffeinate active: not suspending");
			was_inhibited = 1;
			continue;
		}
		was_inhibited = 0;

		suspend_now();
		last_resume = time(NULL);
	}

	syslog(LOG_INFO, "stopping");
	unlink(PID_PATH);
	close(lock_fd);
	close(lid_fd);
	return 0;
}
