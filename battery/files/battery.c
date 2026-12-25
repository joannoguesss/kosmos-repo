/*
 * battery - show the battery, limit its charge and save power.
 *
 * Usage: battery             charge, consumption, health and limit
 *        battery limit N     stop charging at N % (100: no limit)
 *        battery apply       set everything for the present power source
 *
 * There is no daemon: the bootscript and a udev rule run
 * `battery apply` at boot and whenever the charger is plugged or
 * unplugged. The limit is kept in /etc/battery.conf.
 */

#define _DEFAULT_SOURCE
#include <dirent.h>
#include <errno.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef SYS
#define SYS "/sys"
#endif
#ifndef PROC
#define PROC "/proc"
#endif
#ifndef CONF
#define CONF "/etc/battery.conf"
#endif
#define SUPPLY SYS "/class/power_supply"
#define EPP SYS "/devices/system/cpu/cpu[0-9]*/cpufreq/energy_performance_preference"
#define WRITEBACK PROC "/sys/vm/dirty_writeback_centisecs"

#define MIN_LIMIT 40
#define GAP 5           /* start charging again this far below the limit */

static int read_str(const char *dir, const char *file, char *buf, size_t size)
{
	char path[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, file);
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (!fgets(buf, (int)size, f))
		buf[0] = '\0';
	fclose(f);
	buf[strcspn(buf, "\n")] = '\0';
	return 0;
}

static long long read_num(const char *dir, const char *file)
{
	char buf[64];

	return read_str(dir, file, buf, sizeof(buf)) < 0 ? -1 : atoll(buf);
}

static int write_str(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");
	int bad;

	if (!f)
		return -1;
	bad = fputs(text, f) == EOF;
	if (fclose(f) != 0 || bad)
		return -1;
	return 0;
}

static int write_num(const char *dir, const char *file, int n)
{
	char path[512], text[16];

	snprintf(path, sizeof(path), "%s/%s", dir, file);
	snprintf(text, sizeof(text), "%d\n", n);
	return write_str(path, text);
}

/*
 * Call fn for each battery of the computer (not those of a mouse, which
 * have scope "Device"). Returns how many there are.
 */
static int each_battery(int (*fn)(const char *, const char *, int), int arg,
			int *failed)
{
	DIR *d = opendir(SUPPLY);
	struct dirent *e;
	char dir[400], buf[64];
	int n = 0;

	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(dir, sizeof(dir), SUPPLY "/%s", e->d_name);
		if (read_str(dir, "type", buf, sizeof(buf)) < 0 ||
		    strcmp(buf, "Battery") != 0)
			continue;
		if (read_str(dir, "scope", buf, sizeof(buf)) == 0 &&
		    strcmp(buf, "Device") == 0)
			continue;
		n++;
		if (fn(dir, e->d_name, arg) < 0 && failed)
			*failed = 1;
	}
	if (d)
		closedir(d);
	return n;
}

/* 1 on the charger, or if there is no charger to look at (a desktop). */
static int on_mains(void)
{
	DIR *d = opendir(SUPPLY);
	struct dirent *e;
	char dir[400], buf[64];
	int seen = 0, online = 0;

	while (d && (e = readdir(d))) {
		snprintf(dir, sizeof(dir), SUPPLY "/%s", e->d_name);
		if (e->d_name[0] == '.' ||
		    read_str(dir, "type", buf, sizeof(buf)) < 0 ||
		    (strcmp(buf, "Mains") != 0 && strcmp(buf, "USB") != 0))
			continue;
		seen = 1;
		if (read_num(dir, "online") > 0)
			online = 1;
	}
	if (d)
		closedir(d);
	return online || !seen;
}

static int show(const char *dir, const char *name, int unused)
{
	char status[64] = "?";
	long long now, full, design, rate, start, limit;
	double volts, unit = 1e6;

	(void)unused;
	read_str(dir, "status", status, sizeof(status));
	printf("%s  %lld%%  %s", name, read_num(dir, "capacity"), status);

	/* Some batteries count energy (uWh), others charge (uAh). */
	now = read_num(dir, "energy_now");
	full = read_num(dir, "energy_full");
	design = read_num(dir, "energy_full_design");
	rate = read_num(dir, "power_now");
	if (now < 0) {
		now = read_num(dir, "charge_now");
		full = read_num(dir, "charge_full");
		design = read_num(dir, "charge_full_design");
		rate = read_num(dir, "current_now");
		volts = (double)read_num(dir, "voltage_now") / 1e6;
		if (volts > 0)
			unit = 1e6 / volts;
	}
	if (rate > 0) {
		long long left = strcmp(status, "Discharging") == 0 ? now :
			strcmp(status, "Charging") == 0 ? full - now : -1;

		printf("  %.1f W", (double)rate / unit);
		if (left >= 0) {
			long long min = left * 60 / rate;

			printf("  %lld:%02lld %s", min / 60, min % 60,
				status[0] == 'D' ? "left" : "to full");
		}
	}
	putchar('\n');
	if (full > 0 && design > 0)
		printf("health  %lld%%", full * 100 / design);
	if (read_num(dir, "cycle_count") > 0)
		printf("  %lld cycles", read_num(dir, "cycle_count"));
	start = read_num(dir, "charge_control_start_threshold");
	limit = read_num(dir, "charge_control_end_threshold");
	/*
	 * The BIOS of the ThinkPad L480 takes both numbers well but gives
	 * them back swapped. A start of 0 is what we set for "no limit".
	 */
	if (start > limit)
		limit = start;
	else if (start == 0)
		limit = 100;
	if (limit > 0 && limit < 100)
		printf("  charges up to %lld%%", limit);
	else if (limit >= 0)
		printf("  no charge limit");
	putchar('\n');
	return 0;
}

static int set_limit(const char *dir, const char *name, int limit)
{
	int start = limit >= 100 ? 0 : limit - GAP;

	if (read_num(dir, "charge_control_end_threshold") < 0) {
		fprintf(stderr, "battery: %s: this computer has no charge "
			"limit\n", name);
		return -1;
	}
	/* The start must never be above the end: lower it first. */
	write_num(dir, "charge_control_start_threshold", 0);
	if (write_num(dir, "charge_control_end_threshold", limit) < 0) {
		fprintf(stderr, "battery: %s: cannot set the limit: %s\n",
			name, strerror(errno));
		return -1;
	}
	/* Not every computer has a start. */
	write_num(dir, "charge_control_start_threshold", start);
	return 0;
}

static int valid_limit(const char *s)
{
	char *end;
	long n = strtol(s, &end, 10);

	return *s && *end == '\0' && n >= MIN_LIMIT && n <= 100 ? (int)n : -1;
}

/* The limit in the configuration, 100 if there is none. */
static int conf_limit(void)
{
	FILE *f = fopen(CONF, "r");
	char line[128];
	int limit = 100;

	while (f && fgets(line, sizeof(line), f)) {
		line[strcspn(line, " \t\r\n#")] = '\0';
		if (strncmp(line, "limit=", 6) == 0) {
			limit = valid_limit(line + 6);
			if (limit < 0) {
				fprintf(stderr, "battery: %s: bad limit\n",
					CONF);
				limit = 100;
			}
		}
	}
	if (f)
		fclose(f);
	return limit;
}

static int apply(void)
{
	int mains = on_mains(), failed = 0;
	glob_t g;
	size_t i;

	if (each_battery(set_limit, conf_limit(), &failed) == 0)
		return 0;       /* not a laptop: nothing to save */
	/*
	 * Battery: the processor leans towards saving, and written data
	 * goes to the disk every 15 s instead of 5, so that it can sleep.
	 */
	if (glob(EPP, 0, NULL, &g) == 0) {
		for (i = 0; i < g.gl_pathc; i++)
			if (write_str(g.gl_pathv[i], mains ?
			    "balance_performance\n" : "balance_power\n") < 0)
				failed = 1;
		globfree(&g);
	}
	if (write_str(WRITEBACK, mains ? "500\n" : "1500\n") < 0)
		failed = 1;
	return failed;
}

static int save_limit(int limit)
{
	FILE *f = fopen(CONF ".tmp", "w");

	if (!f)
		return -1;
	fprintf(f, "# Read by battery(8). Stop charging at this %%; "
		"100 is no limit.\nlimit=%d\n", limit);
	if (fclose(f) != 0)
		return -1;
	return rename(CONF ".tmp", CONF);
}

int main(int argc, char *argv[])
{
	int limit, failed = 0;

	if (argc == 1) {
		if (each_battery(show, 0, NULL) == 0) {
			puts("no battery");
			return 1;
		}
		return 0;
	}
	if (argc == 2 && strcmp(argv[1], "apply") == 0) {
		if (geteuid() != 0)
			goto root;
		return apply();
	}
	if (argc == 3 && strcmp(argv[1], "limit") == 0) {
		limit = valid_limit(argv[2]);
		if (limit < 0) {
			fprintf(stderr, "battery: the limit goes from %d to "
				"100\n", MIN_LIMIT);
			return 1;
		}
		if (geteuid() != 0)
			goto root;
		if (each_battery(set_limit, limit, &failed) == 0) {
			fprintf(stderr, "battery: no battery\n");
			return 1;
		}
		if (failed)
			return 1;
		if (save_limit(limit) < 0) {
			fprintf(stderr, "battery: %s: %s\n", CONF,
				strerror(errno));
			return 1;
		}
		return 0;
	}
	fprintf(stderr, "usage: battery [limit percent | apply]\n");
	return 1;
root:
	fprintf(stderr, "battery: must run as root\n");
	return 1;
}
