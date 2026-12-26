/*
 * gravity - Gravity, a small process and memory monitor for Kosmos.
 *
 * Usage: gravity [-d seconds]
 *
 * It reads /proc and draws with plain ANSI sequences: only libc, no
 * curses, no daemon. Only the cells that changed are written, so an
 * idle screen costs the terminal almost nothing.
 *
 * Both foot (IBM VGA 8x16) and the Linux console (Lat2-Terminus16)
 * must show it. The console font has no half blocks, so TERM=linux
 * gets full blocks and shades instead.
 */

#define _DEFAULT_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef PROC
#define PROC "/proc"
#endif

#define MAX_COLS 512
#define MAX_ROWS 256
#define MAX_CPUS 256
#define HISTORY  MAX_COLS
#define MIN_COLS 40
#define MIN_ROWS 12

#define FULL   0x2588
#define LOWER  0x2584
#define UPPER  0x2580
#define SHADE  0x2591
#define MEDIUM 0x2592
#define HLINE  0x2500
#define VLINE  0x2502

/* ANSI colours; DEF is the terminal's own. */
enum {
	DEF = 39, BLACK = 30, RED = 91, BROWN = 33, DBLUE = 34,
	GRAY = 37, DIM = 90, YELLOW = 93, BLUE = 94, WHITE = 97
};

struct cell {
	uint32_t ch;
	uint8_t fg, bg;
};

struct proc {
	int pid;
	unsigned uid;
	unsigned long long ticks, start;
	long rss_kb;
	double cpu;
	char state;
	char comm[32];
};

struct cpu {
	unsigned long long total, idle;
};

static struct cell *screen, *shown;
static char *out;
static size_t out_len, out_size;
static int rows, cols;
static int console;             /* TERM=linux */
static int frame_blue;          /* the blue of the logo */

static struct proc *procs, *old_procs;
static size_t nprocs, nold, cap, old_cap;
static struct cpu prev_cpu[MAX_CPUS + 1];
static double cpu_use[MAX_CPUS + 1];    /* [0] is the whole machine */
static int ncpus;
static long mem_total, mem_used, swap_total, swap_used; /* kB */
static double cpu_hist[HISTORY], mem_hist[HISTORY];
static int nhist;
static char load[64], uptime[32];
static long page_kb, hz;
static double last_sample;

static int sort_mem;
static int sel_pid;             /* 0: the cursor stays on the first row */
static int sel_row, scroll, page_rows = 1;
static int confirm_pid;
static unsigned long long confirm_start;
static char confirm_name[32];
static char message[128];
static double message_until;

static struct termios saved_tio;
static volatile sig_atomic_t got_quit, got_resize, got_stop, got_cont;

static void die(const char *what)
{
	perror(what);
	exit(1);
}

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* Read a small file into buf, NUL terminated. Returns the length or -1. */
static long slurp(const char *path, char *buf, size_t size)
{
	size_t len = 0;
	ssize_t n;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return -1;
	while (len < size - 1 && (n = read(fd, buf + len, size - 1 - len)) > 0)
		len += (size_t)n;
	close(fd);
	buf[len] = '\0';
	return (long)len;
}

/* Process names are untrusted: nothing but printable ASCII gets through. */
static void clean(char *s, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		if ((unsigned char)s[i] < 32 || (unsigned char)s[i] > 126)
			s[i] = s[i] == '\0' || s[i] == '\n' ? ' ' : '?';
}

static void size_str(char *buf, size_t size, long kb)
{
	if (kb < 1024 * 1024)
		snprintf(buf, size, "%ld MB", (kb + 512) / 1024);
	else
		snprintf(buf, size, "%.1f GB", kb / (1024.0 * 1024.0));
}

/* ---- reading /proc ---- */

static void read_cpu(void)
{
	static char buf[32768];
	char *line, *next;

	if (slurp(PROC "/stat", buf, sizeof(buf)) < 0)
		die(PROC "/stat");
	ncpus = 0;
	for (line = buf; line && !strncmp(line, "cpu", 3); line = next) {
		unsigned long long v[8] = {0}, total = 0, idle, dt, di;
		int i, slot;

		next = strchr(line, '\n');
		if (next)
			*next++ = '\0';
		if (line[3] == ' ')
			slot = 0;
		else if (ncpus < MAX_CPUS)
			slot = ++ncpus;
		else
			break;
		sscanf(line + strcspn(line, " "),
		       "%llu %llu %llu %llu %llu %llu %llu %llu",
		       &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
		for (i = 0; i < 8; i++)
			total += v[i];
		idle = v[3] + v[4];             /* idle and iowait */
		dt = total - prev_cpu[slot].total;
		di = idle - prev_cpu[slot].idle;
		cpu_use[slot] = prev_cpu[slot].total && total > prev_cpu[slot].total
			&& di <= dt ? (double)(dt - di) / (double)dt : 0;
		prev_cpu[slot].total = total;
		prev_cpu[slot].idle = idle;
	}
}

static long meminfo(const char *buf, const char *key)
{
	const char *p = strstr(buf, key);

	return p ? atol(p + strlen(key)) : 0;
}

static void read_mem(void)
{
	char buf[8192];

	if (slurp(PROC "/meminfo", buf, sizeof(buf)) < 0)
		die(PROC "/meminfo");
	mem_total = meminfo(buf, "MemTotal:");
	mem_used = mem_total - meminfo(buf, "MemAvailable:");
	swap_total = meminfo(buf, "SwapTotal:");
	swap_used = swap_total - meminfo(buf, "SwapFree:");
}

static void read_load(void)
{
	char buf[128];
	double a, b, c;
	long s;

	if (slurp(PROC "/loadavg", buf, sizeof(buf)) > 0 &&
	    sscanf(buf, "%lf %lf %lf", &a, &b, &c) == 3)
		snprintf(load, sizeof(load), "load %.2f %.2f %.2f", a, b, c);
	if (slurp(PROC "/uptime", buf, sizeof(buf)) > 0) {
		s = atol(buf);
		if (s >= 86400)
			snprintf(uptime, sizeof(uptime), "up %ldd %ldh",
				 s / 86400, s / 3600 % 24);
		else
			snprintf(uptime, sizeof(uptime), "up %ldh %02ldm",
				 s / 3600, s / 60 % 60);
	}
}

/* One /proc/PID/stat line has everything a row needs but the command line. */
static int read_stat(int pid, struct proc *p)
{
	char path[64], buf[1024], *open_par, *close_par;
	unsigned long long utime, stime, start;
	long rss;
	size_t n;

	snprintf(path, sizeof(path), PROC "/%d/stat", pid);
	if (slurp(path, buf, sizeof(buf)) < 0)
		return -1;
	/* The name may hold spaces and parentheses: take the last ')'. */
	open_par = strchr(buf, '(');
	close_par = strrchr(buf, ')');
	if (!open_par || !close_par || close_par < open_par)
		return -1;
	if (sscanf(close_par + 1,
		   " %c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu"
		   " %*d %*d %*d %*d %*d %*d %llu %*u %ld",
		   &p->state, &utime, &stime, &start, &rss) != 5)
		return -1;
	n = (size_t)(close_par - open_par - 1);
	if (n >= sizeof(p->comm))
		n = sizeof(p->comm) - 1;
	memcpy(p->comm, open_par + 1, n);
	p->comm[n] = '\0';
	clean(p->comm, n);
	p->pid = pid;
	p->ticks = utime + stime;
	p->start = start;
	p->rss_kb = rss * page_kb;
	p->cpu = 0;
	return 0;
}

static int by_pid(const void *a, const void *b)
{
	return ((const struct proc *)a)->pid - ((const struct proc *)b)->pid;
}

static int by_use(const void *a, const void *b)
{
	const struct proc *p = a, *q = b;

	if (!sort_mem && p->cpu != q->cpu)
		return p->cpu < q->cpu ? 1 : -1;
	if (p->rss_kb != q->rss_kb)
		return p->rss_kb < q->rss_kb ? 1 : -1;
	return p->pid - q->pid;
}

static void read_procs(double elapsed)
{
	struct proc *tmp, key, *prev;
	struct dirent *e;
	struct stat st;
	size_t t;
	DIR *dir;

	/* The last sample becomes the old one, in pid order to search it. */
	tmp = old_procs, old_procs = procs, procs = tmp;
	t = old_cap, old_cap = cap, cap = t;
	nold = nprocs;
	nprocs = 0;
	if (nold)
		qsort(old_procs, nold, sizeof(*old_procs), by_pid);

	dir = opendir(PROC);
	if (!dir)
		die(PROC);
	while ((e = readdir(dir))) {
		if (!isdigit((unsigned char)e->d_name[0]))
			continue;
		if (nprocs == cap) {
			cap = cap ? cap * 2 : 256;
			procs = realloc(procs, cap * sizeof(*procs));
			if (!procs)
				die("realloc");
		}
		if (read_stat(atoi(e->d_name), &procs[nprocs]))
			continue;
		procs[nprocs].uid = fstatat(dirfd(dir), e->d_name, &st, 0) ?
			0 : st.st_uid;
		key.pid = procs[nprocs].pid;
		prev = nold ? bsearch(&key, old_procs, nold, sizeof(*old_procs),
				      by_pid) : NULL;
		if (prev && prev->start == procs[nprocs].start && elapsed > 0 &&
		    procs[nprocs].ticks >= prev->ticks)
			procs[nprocs].cpu = 100.0 *
				(double)(procs[nprocs].ticks - prev->ticks) /
				(double)hz / elapsed;
		nprocs++;
	}
	closedir(dir);
	qsort(procs, nprocs, sizeof(*procs), by_use);
}

static void sample(int keep_history)
{
	double t = now();

	read_cpu();
	read_mem();
	read_load();
	read_procs(last_sample > 0 ? t - last_sample : 0);
	last_sample = t;
	if (!keep_history)
		return;
	if (nhist == HISTORY) {
		memmove(cpu_hist, cpu_hist + 1, (HISTORY - 1) * sizeof(*cpu_hist));
		memmove(mem_hist, mem_hist + 1, (HISTORY - 1) * sizeof(*mem_hist));
		nhist--;
	}
	cpu_hist[nhist] = cpu_use[0];
	mem_hist[nhist] = mem_total ? (double)mem_used / (double)mem_total : 0;
	nhist++;
}

/* ---- drawing into the cell buffer ---- */

static void put(int y, int x, uint32_t ch, int fg, int bg)
{
	struct cell *c;

	if (y < 0 || y >= rows || x < 0 || x >= cols)
		return;
	c = &screen[y * cols + x];
	c->ch = ch;
	c->fg = (uint8_t)fg;
	c->bg = (uint8_t)bg;
}

/* ASCII text, cut at max cells. Returns the cells used. */
static int text(int y, int x, int max, int fg, int bg, const char *fmt, ...)
{
	char buf[MAX_COLS + 1];
	va_list ap;
	int i;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	for (i = 0; buf[i] && i < max; i++)
		put(y, x + i, (unsigned char)buf[i], fg, bg);
	return i;
}

/* A framed panel with a title on the left and a value on the right. */
static void box(int y, int x, int h, int w, const char *title, const char *value)
{
	int i, n;

	for (i = 1; i < w - 1; i++) {
		put(y, x + i, HLINE, frame_blue, DEF);
		put(y + h - 1, x + i, HLINE, frame_blue, DEF);
	}
	for (i = 1; i < h - 1; i++) {
		put(y + i, x, VLINE, frame_blue, DEF);
		put(y + i, x + w - 1, VLINE, frame_blue, DEF);
	}
	put(y, x, 0x250c, frame_blue, DEF);
	put(y, x + w - 1, 0x2510, frame_blue, DEF);
	put(y + h - 1, x, 0x2514, frame_blue, DEF);
	put(y + h - 1, x + w - 1, 0x2518, frame_blue, DEF);
	text(y, x + 2, w - 4, YELLOW, DEF, " %s ", title);
	n = (int)strlen(value);
	if (n && n + (int)strlen(title) + 8 <= w)
		text(y, x + w - n - 4, n + 2, WHITE, DEF, " %s ", value);
}

/* A note set into the bottom line of a panel, at its right end. */
static void footer(int y, int x, int w, const char *s)
{
	int n = (int)strlen(s);

	if (n && n + 6 <= w)
		text(y, x + w - n - 4, n + 2, GRAY, DEF, " %s ", s);
}

static void bar(int y, int x, int w, double v, int fg)
{
	int i, full = (int)(v * w + 0.5);

	for (i = 0; i < w; i++)
		put(y, x + i, i < full ? FULL : SHADE, i < full ? fg : DIM, DEF);
}

/* History, newest at the right, two steps to a row. */
static void graph(int y, int x, int h, int w, const double *hist, int fg)
{
	int col, row;

	for (col = 0; col < w; col++) {
		int i = nhist - w + col, level;

		if (i < 0)
			continue;
		level = (int)(hist[i] * h * 2 + 0.5);
		if (level < 1)
			level = 1;
		for (row = 0; row < h; row++) {
			uint32_t ch;

			if (level >= row * 2 + 2)
				ch = FULL;
			else if (level == row * 2 + 1)
				ch = console ? MEDIUM : LOWER;
			else
				break;
			put(y + h - 1 - row, x + col, ch,
			    hist[i] > 0.85 ? RED : fg, DEF);
		}
	}
}

/*
 * The logo: blue ring, yellow ball with its highlight and shadow. One
 * letter is a pixel. foot gets 14x14 pixels out of half blocks, the
 * console 7x7 out of two full blocks side by side; both fill 14x7 cells.
 */
static const char *const logo_fine[14] = {
	"....BBBBBB....",
	"..BBB.BB.BBB..",
	".BB........BB.",
	".B..........B.",
	"BB...WWYY...BB",
	"B...WWYYYY...B",
	"BB..WYYYYo..BB",
	"BB..YYYYoo..BB",
	"B...YYYooo...B",
	"BB...Yooo...BB",
	".B..........B.",
	".BB........BB.",
	"..BBB.BB.BBB..",
	"....BBBBBB....",
};

static const char *const logo_coarse[7] = {
	"..BBB..",
	".B...B.",
	"B.WYY.B",
	"B.YYo.B",
	"B.Yoo.B",
	".B...B.",
	"..BBB..",
};

static int logo_colour(char c)
{
	switch (c) {
	case 'B': return frame_blue;
	case 'Y': return YELLOW;
	case 'W': return WHITE;
	case 'o': return BROWN;
	}
	return 0;
}

static void logo(int y, int x)
{
	int i, j;

	for (i = 0; i < 7; i++)
		for (j = 0; j < 14; j++) {
			int top, bottom;

			if (console) {
				top = logo_colour(logo_coarse[i][j / 2]);
				if (top)
					put(y + i, x + j, FULL, top, DEF);
				continue;
			}
			top = logo_colour(logo_fine[i * 2][j]);
			bottom = logo_colour(logo_fine[i * 2 + 1][j]);
			if (top && top == bottom)
				put(y + i, x + j, FULL, top, DEF);
			else if (top && bottom)
				put(y + i, x + j, UPPER, top, bottom + 10);
			else if (top)
				put(y + i, x + j, UPPER, top, DEF);
			else if (bottom)
				put(y + i, x + j, LOWER, bottom, DEF);
		}
}

static void cpu_panel(int y, int x, int h, int w)
{
	int inner = w - 4, cell = 5, per_row = inner / cell, core_rows, i;
	char value[16];

	snprintf(value, sizeof(value), "%.0f%%", cpu_use[0] * 100);
	box(y, x, h, w, "CPU", value);
	footer(y + h - 1, x, w, load);
	/* Many cores on a narrow panel: drop the % sign to fit more. */
	if (per_row * 2 < ncpus) {
		cell = 4;
		per_row = inner / cell;
	}
	core_rows = (ncpus + per_row - 1) / per_row;
	if (core_rows > h - 4)
		core_rows = h - 4 > 1 ? h - 4 : 1;
	graph(y + 1, x + 2, h - 2 - core_rows, inner, cpu_hist, YELLOW);
	for (i = 0; i < ncpus && i < per_row * core_rows; i++) {
		int cy = y + h - 1 - core_rows + i / per_row;
		int cx = x + 2 + i % per_row * cell;
		double v = cpu_use[i + 1];
		int fg = v > 0.85 ? RED : v > 0.3 ? YELLOW : GRAY;

		if (i == per_row * core_rows - 1 && ncpus > i + 1)
			text(cy, cx, cell, DIM, DEF, "%*s%d", cell - 3, "+",
			     ncpus - i);
		else if (cell == 5)
			text(cy, cx, cell, fg, DEF, "%4.0f%%", v * 100);
		else
			text(cy, cx, cell, fg, DEF, "%4.0f", v * 100);
	}
}

static void ram_panel(int y, int x, int h, int w)
{
	int inner = w - 4, gap = h >= 9, graph_rows = h - 5 - gap;
	double v = mem_total ? (double)mem_used / (double)mem_total : 0;
	char value[16], used[24], total[24];

	snprintf(value, sizeof(value), "%.0f%%", v * 100);
	box(y, x, h, w, "RAM", value);
	size_str(used, sizeof(used), mem_used);
	size_str(total, sizeof(total), mem_total);
	text(y + 1, x + 2, inner, WHITE, DEF, "%s of %s used", used, total);
	if (h > 3)
		bar(y + 2, x + 2, inner, v, v > 0.85 ? RED : BLUE);
	if (graph_rows > 0)
		graph(y + 3 + gap, x + 2, graph_rows, inner, mem_hist, BLUE);
	if (graph_rows >= 0) {
		if (swap_total) {
			size_str(used, sizeof(used), swap_used);
			size_str(total, sizeof(total), swap_total);
			text(y + h - 2, x + 2, inner, GRAY, DEF,
			     "swap %s of %s", used, total);
		} else {
			text(y + h - 2, x + 2, inner, GRAY, DEF, "no swap");
		}
	}
}

static const char *user_name(unsigned uid)
{
	static struct { unsigned uid; char name[12]; } cache[32];
	static int n, next;
	struct passwd *pw;
	int i;

	for (i = 0; i < n; i++)
		if (cache[i].uid == uid)
			return cache[i].name;
	i = next;
	next = (next + 1) % 32;
	if (n < 32)
		n++;
	cache[i].uid = uid;
	pw = getpwuid(uid);
	if (pw)
		snprintf(cache[i].name, sizeof(cache[i].name), "%s", pw->pw_name);
	else
		snprintf(cache[i].name, sizeof(cache[i].name), "%u", uid);
	return cache[i].name;
}

/* The command line with its path cut off; [name] for kernel threads. */
static void command(const struct proc *p, char *buf, size_t size)
{
	char path[64], raw[512], *arg0, *slash;
	long len;

	snprintf(path, sizeof(path), PROC "/%d/cmdline", p->pid);
	len = slurp(path, raw, sizeof(raw));
	if (len <= 0) {
		snprintf(buf, size, p->state == 'Z' ? "[%s] zombie" : "[%s]",
			 p->comm);
		return;
	}
	arg0 = raw;
	slash = raw[0] == '/' ? strrchr(raw, '/') : NULL;
	if (slash) {
		len -= slash + 1 - raw;
		arg0 = slash + 1;
	}
	while (len > 0 && arg0[len - 1] == '\0')
		len--;
	clean(arg0, (size_t)len);
	snprintf(buf, size, "%.*s", (int)len, arg0);
}

/* Where the cursor is, following the chosen process across refreshes. */
static void place_cursor(void)
{
	size_t i;

	if (!sel_pid)
		sel_row = 0;
	else
		for (i = 0; i < nprocs; i++)
			if (procs[i].pid == sel_pid) {
				sel_row = (int)i;
				break;
			}
	if (sel_row >= (int)nprocs)
		sel_row = nprocs ? (int)nprocs - 1 : 0;
	if (sel_row < scroll)
		scroll = sel_row;
	if (sel_row >= scroll + page_rows)
		scroll = sel_row - page_rows + 1;
	if (scroll > (int)nprocs - page_rows)
		scroll = (int)nprocs - page_rows;
	if (scroll < 0 || !sel_pid)
		scroll = 0;
}

static void process_panel(int y, int h)
{
	int w = cols, inner = w - 2, i, x;
	char value[48], mem[24], cmd[512];
	int user_w = w >= 56 ? 9 : 0;

	snprintf(value, sizeof(value), "%zu, by %s", nprocs,
		 sort_mem ? "memory" : "CPU");
	box(y, 0, h, w, "PROCESSES", value);
	page_rows = h - 3 > 0 ? h - 3 : 1;
	place_cursor();

	x = 2 + text(y + 1, 2, inner - 2, DIM, DEF, "%7s ", "PID");
	if (user_w)
		x += text(y + 1, x, user_w, DIM, DEF, "%-9s", "USER");
	text(y + 1, x, w - 2 - x, DIM, DEF, "%6s %9s  %s", "CPU%", "MEM",
	     "COMMAND");

	for (i = 0; i < page_rows && scroll + i < (int)nprocs; i++) {
		struct proc *p = &procs[scroll + i];
		int ly = y + 2 + i, on = scroll + i == sel_row, c;
		int bg = on ? 44 : DEF;

		for (c = 1; on && c < w - 1; c++)
			put(ly, c, ' ', WHITE, bg);
		x = 2 + text(ly, 2, inner - 2, on ? WHITE : GRAY, bg, "%7d ",
			     p->pid);
		if (user_w)
			x += text(ly, x, user_w, on ? WHITE : DIM, bg, "%-8.8s ",
				  user_name(p->uid));
		x += text(ly, x, w - 2 - x,
			  on ? WHITE : p->cpu >= 50 ? RED :
			  p->cpu >= 1 ? YELLOW : GRAY, bg, "%6.1f ", p->cpu);
		size_str(mem, sizeof(mem), p->rss_kb);
		x += text(ly, x, w - 2 - x, WHITE, bg, "%9s  ", mem);
		command(p, cmd, sizeof(cmd));
		text(ly, x, w - 2 - x, on ? WHITE : GRAY, bg, "%s", cmd);
	}

	if (confirm_pid)
		text(y + h - 1, 2, w - 4, RED, DEF, " Kill %d (%s)?  y / n ",
		     confirm_pid, confirm_name);
	else if (message[0] && now() < message_until)
		text(y + h - 1, 2, w - 4, RED, DEF, " %s ", message);
	else {
		text(y + h - 1, 2, w - 4, GRAY, DEF,
		     " q quit  c cpu  m memory  k kill ");
		if (w >= 56)
			footer(y + h - 1, 0, w, uptime);
	}
}

static void draw(void)
{
	int i, top, left, logo_w;

	for (i = 0; i < rows * cols; i++) {
		screen[i].ch = ' ';
		screen[i].fg = DEF;
		screen[i].bg = DEF;
	}
	if (cols < MIN_COLS || rows < MIN_ROWS) {
		text(0, 0, cols, DEF, DEF, "gravity needs %dx%d", MIN_COLS, MIN_ROWS);
		return;
	}
	if (cols >= 80 && rows >= 20) {
		top = 9;
		logo_w = 15;
	} else {
		top = rows >= 20 ? 9 : 5;
		logo_w = 0;
	}
	left = (cols - logo_w) / 2;
	cpu_panel(0, 0, top, left);
	ram_panel(0, left, top, cols - logo_w - left);
	if (logo_w) {
		logo(0, cols - 14);
		text(7, cols - 11, 7, YELLOW, DEF, "GRAVITY");
	}
	process_panel(top, rows - top);
}

/* ---- the terminal ---- */

static void emit(const char *s, size_t n)
{
	if (out_len + n > out_size)
		return;
	memcpy(out + out_len, s, n);
	out_len += n;
}

static void emit_str(const char *s)
{
	emit(s, strlen(s));
}

static void emit_utf8(uint32_t c)
{
	char b[3];

	if (c < 0x80) {
		b[0] = (char)c;
		emit(b, 1);
	} else {                /* every glyph used here is in the BMP */
		b[0] = (char)(0xe0 | c >> 12);
		b[1] = (char)(0x80 | (c >> 6 & 0x3f));
		b[2] = (char)(0x80 | (c & 0x3f));
		emit(b, 3);
	}
}

static void flush_out(void)
{
	size_t done = 0;

	while (done < out_len) {
		ssize_t n = write(STDOUT_FILENO, out + done, out_len - done);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			got_quit = 1;
			break;
		}
		done += (size_t)n;
	}
	out_len = 0;
}

/* Write what differs from what the terminal already shows. */
static void render(void)
{
	char seq[32];
	int y, x, at_y = -1, at_x = -1, fg = -1, bg = -1;

	for (y = 0; y < rows; y++)
		for (x = 0; x < cols; x++) {
			struct cell *c = &screen[y * cols + x];
			struct cell *s = &shown[y * cols + x];

			if (c->ch == s->ch && c->fg == s->fg && c->bg == s->bg)
				continue;
			if (y != at_y || x != at_x) {
				snprintf(seq, sizeof(seq), "\033[%d;%dH",
					 y + 1, x + 1);
				emit_str(seq);
			}
			if (c->fg != fg || c->bg != bg) {
				fg = c->fg;
				bg = c->bg;
				/* 39 is the default foreground, 49 the background. */
				snprintf(seq, sizeof(seq), "\033[0;%d;%dm", fg,
					 bg == DEF ? 49 : bg);
				emit_str(seq);
			}
			emit_utf8(c->ch);
			*s = *c;
			at_y = y;
			at_x = x + 1;
		}
	flush_out();
}

static void resize(void)
{
	struct winsize ws;

	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) || !ws.ws_col || !ws.ws_row) {
		ws.ws_col = 80;
		ws.ws_row = 24;
	}
	cols = ws.ws_col > MAX_COLS ? MAX_COLS : ws.ws_col;
	rows = ws.ws_row > MAX_ROWS ? MAX_ROWS : ws.ws_row;
	free(screen);
	free(shown);
	free(out);
	screen = calloc((size_t)(rows * cols), sizeof(*screen));
	shown = calloc((size_t)(rows * cols), sizeof(*shown));
	out_size = (size_t)(rows * cols) * 24 + 64;
	out = malloc(out_size);
	if (!screen || !shown || !out)
		die("malloc");
	out_len = 0;
	emit_str("\033[0m\033[2J");
}

static void term_enter(void)
{
	struct termios t = saved_tio;

	t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
	t.c_iflag &= ~(tcflag_t)(IXON | ICRNL);
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);
	/* Own screen if there is one, no cursor, no wrapping. */
	fputs("\033[?1049h\033[?25l\033[?7l", stdout);
	fflush(stdout);
}

static void term_leave(void)
{
	fputs("\033[0m\033[2J\033[H\033[?7h\033[?25h\033[?1049l", stdout);
	fflush(stdout);
	tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_tio);
}

static void on_signal(int sig)
{
	if (sig == SIGWINCH)
		got_resize = 1;
	else if (sig == SIGTSTP)
		got_stop = 1;
	else if (sig == SIGCONT)
		got_cont = 1;
	else
		got_quit = 1;
}

static void catch_signals(void)
{
	static const int sigs[] = {
		SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGWINCH, SIGTSTP, SIGCONT
	};
	struct sigaction sa;
	size_t i;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	for (i = 0; i < sizeof(sigs) / sizeof(*sigs); i++)
		sigaction(sigs[i], &sa, NULL);
}

/* ---- keys ---- */

static void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(message, sizeof(message), fmt, ap);
	va_end(ap);
	message_until = now() + 4;
}

static void move_cursor(int by)
{
	int row = sel_row + by;

	if (row >= (int)nprocs)
		row = (int)nprocs - 1;
	if (row <= 0) {
		sel_pid = 0;
		sel_row = 0;
	} else {
		sel_row = row;
		sel_pid = procs[row].pid;
	}
}

static void kill_confirmed(void)
{
	struct proc p;

	/* The number may belong to another process by now. */
	if (read_stat(confirm_pid, &p) || p.start != confirm_start)
		say("Process %d is already gone", confirm_pid);
	else if (kill(confirm_pid, SIGTERM))
		say("Cannot kill %d: %s", confirm_pid, strerror(errno));
	else
		say("Asked %d to end", confirm_pid);
}

/* One key from buf. Returns the bytes it took. */
static size_t key(const char *buf, size_t n)
{
	static const struct { const char *seq; int by; } moves[] = {
		{ "\033[A", -1 }, { "\033OA", -1 },
		{ "\033[B", 1 }, { "\033OB", 1 },
		{ "\033[5~", -1000 }, { "\033[6~", 1000 },
		{ "\033[H", -1000000 }, { "\033[1~", -1000000 },
		{ "\033[F", 1000000 }, { "\033[4~", 1000000 },
	};
	size_t i, len;

	if (confirm_pid) {
		if (buf[0] == 'y' || buf[0] == 'Y')
			kill_confirmed();
		confirm_pid = 0;
		return n;       /* drop whatever came with the answer */
	}
	if (buf[0] == '\033') {
		for (i = 0; i < sizeof(moves) / sizeof(*moves); i++) {
			len = strlen(moves[i].seq);
			if (len <= n && !memcmp(buf, moves[i].seq, len)) {
				int by = moves[i].by;

				if (by == 1000 || by == -1000)
					by = by / 1000 * page_rows;
				move_cursor(by);
				return len;
			}
		}
		return n;       /* some other special key */
	}
	switch (buf[0]) {
	case 'q':
	case 'Q':
	case 3:                 /* Ctrl+C */
		got_quit = 1;
		break;
	case 26:                /* Ctrl+Z */
		got_stop = 1;
		break;
	case 'c':
	case 'm':
		sort_mem = buf[0] == 'm';
		if (nprocs)
			qsort(procs, nprocs, sizeof(*procs), by_use);
		sel_pid = 0;
		break;
	case 'k':
		if (nprocs) {
			confirm_pid = procs[sel_row].pid;
			confirm_start = procs[sel_row].start;
			snprintf(confirm_name, sizeof(confirm_name), "%s",
				 procs[sel_row].comm);
		}
		break;
	}
	return 1;
}

int main(int argc, char **argv)
{
	double delay = 2.0, next;
	const char *term = getenv("TERM");
	int c;

	while ((c = getopt(argc, argv, "d:h")) != -1) {
		if (c == 'd') {
			delay = atof(optarg);
			if (delay >= 0.2 && delay <= 60)
				continue;
			fprintf(stderr, "gravity: delay goes from 0.2 to 60 seconds\n");
			return 2;
		}
		fprintf(c == 'h' ? stdout : stderr, "usage: gravity [-d seconds]\n");
		return c == 'h' ? 0 : 2;
	}
	if (!isatty(STDIN_FILENO) || tcgetattr(STDIN_FILENO, &saved_tio) ||
	    !isatty(STDOUT_FILENO)) {
		fprintf(stderr, "gravity: it needs a terminal\n");
		return 1;
	}
	console = term && !strcmp(term, "linux");
	/* In the console, 34 is a dark blue; 94 is the one of the logo. */
	frame_blue = console ? BLUE : DBLUE;
	page_kb = sysconf(_SC_PAGESIZE) / 1024;
	hz = sysconf(_SC_CLK_TCK);

	/* A first pair of samples close together, so there is something to show. */
	sample(0);
	usleep(200000);
	sample(1);

	catch_signals();
	term_enter();
	atexit(term_leave);
	resize();
	next = now() + delay;

	while (!got_quit) {
		struct pollfd fd = { STDIN_FILENO, POLLIN, 0 };
		double left;
		char buf[64];
		ssize_t n;
		size_t i;

		if (got_stop) {
			got_stop = 0;
			term_leave();
			raise(SIGSTOP);
			got_cont = 1;
		}
		if (got_cont) {
			got_cont = 0;
			term_enter();
			got_resize = 1;
		}
		if (got_resize) {
			got_resize = 0;
			resize();
		}
		draw();
		render();

		left = next - now();
		c = poll(&fd, 1, left > 0 ? (int)(left * 1000) + 1 : 0);
		if (c > 0) {
			n = read(STDIN_FILENO, buf, sizeof(buf));
			if (n <= 0 && !(n < 0 && errno == EINTR))
				break;          /* the terminal is gone */
			for (i = 0; n > 0 && i < (size_t)n; )
				i += key(buf + i, (size_t)n - i);
		}
		if (now() >= next) {
			sample(1);
			next = now() + delay;
		}
	}
	return 0;
}
