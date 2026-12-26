/*
 * bright - show or change the brightness of the screen.
 *
 * Usage: bright         show it, in %
 *        bright N       set it to N %
 *        bright +N      N points brighter
 *        bright -N      N points darker
 *
 * It never goes under 1 %, so the screen cannot be left black. A udev
 * rule lets the group video write to it: no root needed.
 */

#define _DEFAULT_SOURCE
#include <errno.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SYS
#define SYS "/sys/class/backlight/*"
#endif

static long read_num(const char *dir, const char *file)
{
	char path[512];
	long n = -1;
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, file);
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (fscanf(f, "%ld", &n) != 1)
		n = -1;
	fclose(f);
	return n;
}

int main(int argc, char *argv[])
{
	const char *arg = argc == 2 ? argv[1] : "", *dir;
	const char *digits = arg + (*arg == '+' || *arg == '-');
	char path[512];
	long max, cur, pct, want;
	size_t len = strlen(digits);
	glob_t g;
	FILE *f;

	if (argc > 2 || (argc == 2 && (len < 1 || len > 3 ||
	    strspn(digits, "0123456789") != len))) {
		fputs("usage: bright [N | +N | -N]    (percent)\n", stderr);
		return 1;
	}
	if (glob(SYS, 0, NULL, &g) != 0) {
		fputs("bright: this screen has no brightness to set\n", stderr);
		return 1;
	}
	dir = g.gl_pathv[0];
	max = read_num(dir, "max_brightness");
	cur = read_num(dir, "brightness");
	if (max <= 0 || cur < 0) {
		fprintf(stderr, "bright: cannot read %s\n", dir);
		return 1;
	}
	pct = (cur * 100 + max / 2) / max;
	if (argc == 1) {
		printf("%ld%%\n", pct);
		return 0;
	}

	want = atol(digits);
	if (*arg == '+')
		want = pct + want;
	else if (*arg == '-')
		want = pct - want;
	if (want > 100)
		want = 100;
	if (want < 1)
		want = 1;
	cur = want * max / 100;
	if (cur < 1)
		cur = 1;
	snprintf(path, sizeof(path), "%s/brightness", dir);
	f = fopen(path, "w");
	if (!f || fprintf(f, "%ld\n", cur) < 0 || fclose(f) != 0) {
		fprintf(stderr, "bright: %s: %s\n", path, strerror(errno));
		return 1;
	}
	return 0;
}
