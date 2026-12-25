/*
 * ntp - set the clock from the network, once.
 *
 * Asks a time server a few times, keeps the answer that travelled
 * least, and corrects the clock: a jump if it is far off, a slow
 * adjustment (adjtime) if it is close, so time never goes back for
 * nothing. There is no daemon: dhcp(8) runs it through
 * /usr/lib/net/online whenever the network comes up or a lease renews.
 *
 * Usage: ntp [-n] [server...]
 *   -n  only show how far off the clock is
 *
 * Without servers it uses those in /etc/ntp.conf, one per line.
 */

#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#ifndef CONF
#define CONF "/etc/ntp.conf"
#endif
#ifndef PORT
#define PORT "123"
#endif
#define LOCK "/run/ntp.lock"

#define SAMPLES   4
#define TIMEOUT   2000          /* ms to wait for each answer */
#define ROUNDS    5             /* the network may be a few seconds late */
#define JUMP      0.5           /* seconds: above this, step the clock */
#define MAX_DELAY 1.5           /* a slower answer says too little */
#define MAX_SERVERS 8

#define NSEC   1000000000LL
#define EPOCH  2208988800LL     /* 1900 to 1970, in seconds */
#define FLOOR  1767225600LL     /* 2026-01-01: no true time is earlier */

static int to_log;

static void say(int prio, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	if (to_log) {
		vsyslog(prio, fmt, ap);
	} else {
		FILE *f = prio <= LOG_WARNING ? stderr : stdout;

		if (f == stderr)
			fputs("ntp: ", f);
		vfprintf(f, fmt, ap);
		fputc('\n', f);
	}
	va_end(ap);
}

static int64_t now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	return ts.tv_sec * NSEC + ts.tv_nsec;
}

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
		(uint32_t)p[2] << 8 | p[3];
}

/*
 * NTP time to nanoseconds since 1970. Its 32 bits of seconds wrap in
 * 2036; as in RFC 4330, a clear top bit means after that.
 */
static int64_t stamp(const uint8_t *p)
{
	int64_t s = get32(p), frac = get32(p + 4);

	if (!(p[0] & 0x80))
		s += 1LL << 32;
	return (s - EPOCH) * NSEC + (frac * NSEC >> 32);
}

/*
 * One question. 0 and the offset and delay in seconds, -1 if there was
 * no good answer, -2 if the server asks to be left alone.
 */
static int ask(int fd, double *offset, double *delay)
{
	uint8_t q[48], a[512];
	struct pollfd p = { fd, POLLIN, 0 };
	int64_t t1, t2, t3, t4, end;
	ssize_t n;

	/*
	 * The server copies our transmit time into its answer. Random
	 * bytes there do not tell it our clock, and prove that whoever
	 * answers saw the question.
	 */
	memset(q, 0, sizeof(q));
	q[0] = 4 << 3 | 3;              /* version 4, client */
	if (getrandom(q + 40, 8, 0) != 8)
		return -1;
	t1 = now();
	if (send(fd, q, sizeof(q), 0) != sizeof(q))
		return -1;
	end = t1 + TIMEOUT * (NSEC / 1000);
	for (;;) {
		int left = (int)((end - now()) / (NSEC / 1000));

		if (left <= 0 || left > TIMEOUT || poll(&p, 1, left) <= 0)
			return -1;
		n = recv(fd, a, sizeof(a), MSG_DONTWAIT);
		t4 = now();
		if (n < 0)
			return -1;
		if (n >= 48 && memcmp(a + 24, q + 40, 8) == 0)
			break;
	}
	if ((a[0] & 7) != 4)
		return -1;
	if (a[1] == 0)
		return -2;              /* "kiss of death" */
	/* Not synchronised itself, or no transmit time. */
	if (a[0] >> 6 == 3 || a[1] > 15 ||
	    (get32(a + 40) == 0 && get32(a + 44) == 0))
		return -1;
	t2 = stamp(a + 32);
	t3 = stamp(a + 40);
	if (t3 / NSEC < FLOOR || t3 < t2)
		return -1;
	*delay = (double)((t4 - t1) - (t3 - t2)) / NSEC;
	*offset = ((double)(t2 - t1) + (double)(t3 - t4)) / 2 / NSEC;
	return *delay < -0.001 || *delay > MAX_DELAY ? -1 : 0;
}

/* The best of a few answers of one address. */
static int sample(const struct addrinfo *ai, double *offset, double *delay)
{
	double o, d;
	int fd, i, r, got = 0;

	fd = socket(ai->ai_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	/* Connected: the kernel drops packets from anyone else. */
	if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
		for (i = 0; i < SAMPLES; i++) {
			if (i)
				usleep(250000);
			r = ask(fd, &o, &d);
			if (r == -2 || (r < 0 && !got && i == 1))
				break;
			if (r == 0 && (!got || d < *delay)) {
				*offset = o;
				*delay = d;
				got = 1;
			}
		}
	close(fd);
	return got ? 0 : -1;
}

static int try_server(const char *name, double *offset, double *delay)
{
	struct addrinfo hints, *list, *ai;
	int r;

	memset(&hints, 0, sizeof(hints));
	hints.ai_socktype = SOCK_DGRAM;
	hints.ai_flags = AI_ADDRCONFIG;
	if (getaddrinfo(name, PORT, &hints, &list) != 0)
		return -1;
	r = -1;
	for (ai = list; ai && r < 0; ai = ai->ai_next)
		r = sample(ai, offset, delay);
	freeaddrinfo(list);
	return r;
}

static int correct(double offset)
{
	if (fabs(offset) >= JUMP) {
		int64_t t = now() + (int64_t)(offset * NSEC);
		struct timespec ts;

		ts.tv_sec = t / NSEC;
		ts.tv_nsec = t % NSEC;
		return clock_settime(CLOCK_REALTIME, &ts);
	} else {
		struct timeval tv;
		long us = (long)(offset * 1e6);

		tv.tv_sec = us / 1000000;
		tv.tv_usec = us % 1000000;
		return adjtime(&tv, NULL);
	}
}

static int read_conf(char *names[], int max)
{
	static char line[MAX_SERVERS][256];
	FILE *f = fopen(CONF, "r");
	int n = 0;

	if (!f)
		return 0;
	while (n < max && fgets(line[n], sizeof(line[n]), f)) {
		char *s = line[n] + strspn(line[n], " \t");

		s[strcspn(s, " \t\r\n#")] = '\0';
		if (*s)
			names[n++] = s;
	}
	fclose(f);
	return n;
}

int main(int argc, char *argv[])
{
	char *conf[MAX_SERVERS], **names = argv;
	double offset = 0, delay = 0;
	int c, i, n, round, fd, dry_run = 0;

	while ((c = getopt(argc, argv, "n")) != -1) {
		if (c != 'n') {
			fprintf(stderr, "usage: ntp [-n] [server...]\n");
			return 1;
		}
		dry_run = 1;
	}
	to_log = !isatty(2) && !dry_run;
	openlog("ntp", LOG_PID, LOG_DAEMON);
	names += optind;
	n = argc - optind;
	if (n == 0) {
		names = conf;
		n = read_conf(conf, MAX_SERVERS);
	}
	if (n == 0) {
		say(LOG_ERR, "no servers in %s", CONF);
		return 1;
	}
	if (!dry_run) {
		if (geteuid() != 0) {
			say(LOG_ERR, "must run as root (or use -n)");
			return 1;
		}
		/* Cable and wifi may come up together: one is enough. */
		fd = open(LOCK, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
		if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) < 0) {
			say(LOG_WARNING, "already running");
			return 1;
		}
	}
	for (round = 0; round < ROUNDS; round++) {
		if (round)
			sleep(1u << round);
		for (i = 0; i < n; i++)
			if (try_server(names[i], &offset, &delay) == 0)
				goto found;
		if (dry_run)
			break;
	}
	say(LOG_WARNING, "no answer from any server");
	return 1;
found:
	if (!dry_run && correct(offset) < 0) {
		say(LOG_ERR, "cannot set the clock: %s", strerror(errno));
		return 1;
	}
	say(LOG_INFO, "clock %.3f s %s%s (%s, %.0f ms away)", fabs(offset),
		offset < 0 ? "ahead" : "behind",
		dry_run ? "" : fabs(offset) >= JUMP ? ", set" : ", adjusting",
		names[i], delay * 1000);
	return 0;
}
