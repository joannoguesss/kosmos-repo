/*
 * kpm - the Kosmos package manager.
 *
 * Packages come ready made from a Kosmos release, or are built from a
 * recipe. A recipe is a directory in $KPM_REPO (/var/db/kosmos/repo):
 *
 *   version   one line, e.g. "2.23"
 *   source    one "url sum" pair per line (md5 or sha256), or a path
 *             relative to the recipe for files kept in it; archives are
 *             unpacked into the build directory (top directory
 *             stripped), any other file (a patch, say) is copied there;
 *             a third word "keep" copies an archive too, for the build
 *             script to unpack
 *   depends   optional, one package name per line
 *   makedepends
 *             optional, the same, for what only the build needs; it is
 *             not written down in the package nor in the index
 *   build     sh script run inside the build directory, $1 = DESTDIR
 *   post-install
 *             optional sh script run in / after installing to /;
 *             $KPM_OLD is the version it replaces, if any
 *   keep-old  optional, empty: an upgrade keeps the files of the
 *             version before (the kernel)
 *   no-strip  optional, empty: leave debugging symbols alone
 *
 * A package is a .tar.zst of its files plus .kpm/, which holds version,
 * depends, size, and post-install and keep-old if the recipe has them.
 *
 * A release is a directory on a web server with the packages, "index"
 * (what there is, with the sha256 of each) and "index.sig" (Ed25519, by
 * the main key). "key" is the main key, signed by the reserve key.
 *
 * A capsule is a program sealed in /opt/capsule/<name> with its own libraries
 * (see capsule(1)). "capsules" and "capsules.sig", in a release of their own
 * called "capsules", say which there are and in what version. What each one is made
 * of is a small signed definition, which mkcapsule.sh turns into the capsule. A
 * capsule is built beside the one in use and swapped with it whole, the one
 * before is kept, and data/ is never touched. kpm writes nothing about a
 * capsule outside its folder, so removing the folder removes the capsule.
 *
 * Nothing is unpacked over the system. Everything goes first to
 * var/db/kosmos/txn, on the same disk, with hard links to the files it
 * will replace and a plan; then each file is put in place with
 * rename(2). A plan cut short is finished, or undone, by the next run.
 *
 * Only libc. Downloads are done by ncp, sums by md5sum and sha256sum,
 * signatures by openssl, packing by tar and zstd, building by sh. Linked
 * statically: it must work when the system's libc does not.
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef NCP
#define NCP "ncp"
#endif

#ifndef URL
#define URL "https://github.com/joannoguesss/kosmos-repo/releases"
#endif
#ifndef KEYS
#define KEYS "/usr/share/kosmos/keys"
#endif

#define MAX_DEPTH 32
#define TRIES 5
#define NEWDB "var/db/kosmos/installed"

struct list {
	char **v;
	size_t n;
};

static const char *repo, *root, *cache, *url_base, *keys;
static char top[PATH_MAX]; /* $KPM_ROOT/var/db/kosmos */
static char db[PATH_MAX];  /* top/installed */
static char txn[PATH_MAX]; /* top/txn */
static char capsuledir[PATH_MAX]; /* $KPM_ROOT/opt/capsule */
static int failed;         /* exit status */
static long update_id;     /* the update under way, once it changes anything */

static void die(const char *fmt, ...)
{
	va_list ap;

	fputs("kpm: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
}

static void msg(const char *fmt, ...)
{
	va_list ap;

	fputs("-> ", stdout);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
	fflush(stdout);
}

static void *xmalloc(size_t n)
{
	void *p = malloc(n);

	if (!p)
		die("out of memory");
	return p;
}

static char *xstrdup(const char *s)
{
	return strcpy(xmalloc(strlen(s) + 1), s);
}

/* snprintf into a PATH_MAX buffer, dying on overflow. */
static char *pathf(char *buf, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, PATH_MAX, fmt, ap);
	va_end(ap);
	if (n < 0 || n >= PATH_MAX)
		die("path too long");
	return buf;
}

static int exists(const char *path)
{
	struct stat st;

	return lstat(path, &st) == 0;
}

static void mkdirs(const char *path)
{
	char buf[PATH_MAX], *p;

	pathf(buf, "%s", path);
	for (p = buf + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(buf, 0755) < 0 && errno != EEXIST)
			die("mkdir %s: %s", buf, strerror(errno));
		*p = '/';
	}
	if (mkdir(buf, 0755) < 0 && errno != EEXIST)
		die("mkdir %s: %s", buf, strerror(errno));
}

/*
 * Run argv in dir (NULL: here). If out is set, stdout goes to that file;
 * with /dev/null, stderr too.
 * Returns 1 on exit status 0.
 */
static int run(const char *dir, const char *out, char *const argv[])
{
	pid_t pid;
	int status, fd;

	fflush(stdout);
	pid = fork();
	if (pid < 0)
		die("fork: %s", strerror(errno));
	if (pid == 0) {
		if (dir && chdir(dir) < 0) {
			fprintf(stderr, "kpm: cd %s: %s\n", dir, strerror(errno));
			_exit(127);
		}
		if (out) {
			fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
			if (fd < 0 || dup2(fd, 1) < 0) {
				fprintf(stderr, "kpm: %s: %s\n", out, strerror(errno));
				_exit(127);
			}
			if (strcmp(out, "/dev/null") == 0)
				dup2(fd, 2);
			close(fd);
		}
		execvp(argv[0], argv);
		fprintf(stderr, "kpm: %s: %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			die("waitpid: %s", strerror(errno));
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void rmrf(const char *path)
{
	char *argv[] = { "rm", "-rf", (char *)path, NULL };

	if (!run(NULL, NULL, argv))
		die("cannot remove %s", path);
}

static void add(struct list *l, const char *s)
{
	if (l->n % 64 == 0) {
		l->v = realloc(l->v, (l->n + 64) * sizeof(*l->v));
		if (!l->v)
			die("out of memory");
	}
	l->v[l->n++] = xstrdup(s);
}

/* Read a file into a list of lines, without '\n'. Missing file: empty. */
static struct list read_lines(const char *path)
{
	struct list l = { NULL, 0 };
	char *line = NULL;
	size_t len = 0;
	ssize_t r;
	FILE *f = fopen(path, "r");

	if (!f) {
		if (errno != ENOENT)
			die("%s: %s", path, strerror(errno));
		return l;
	}
	while ((r = getline(&line, &len, f)) != -1) {
		if (r > 0 && line[r - 1] == '\n')
			line[--r] = '\0';
		add(&l, line);
	}
	free(line);
	fclose(f);
	return l;
}

static void free_list(struct list *l)
{
	size_t i;

	for (i = 0; i < l->n; i++)
		free(l->v[i]);
	free(l->v);
	l->v = NULL;
	l->n = 0;
}

static int in_list(const struct list *l, const char *s)
{
	size_t i;

	for (i = 0; i < l->n; i++)
		if (strcmp(l->v[i], s) == 0)
			return 1;
	return 0;
}

/* Strip comments and surrounding blanks in place. */
static char *clean(char *s)
{
	char *e;

	if ((e = strchr(s, '#')))
		*e = '\0';
	while (*s == ' ' || *s == '\t')
		s++;
	e = s + strlen(s);
	while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r'))
		*--e = '\0';
	return s;
}

/* First non-empty line of a file into buf; 0 if there is none. */
static int read_word(const char *path, char *buf, size_t size)
{
	struct list l = read_lines(path);
	size_t i;
	int found = 0;

	for (i = 0; i < l.n && !found; i++) {
		char *s = clean(l.v[i]);

		if (*s) {
			snprintf(buf, size, "%s", s);
			found = 1;
		}
	}
	free_list(&l);
	return found;
}

static int installed_release(char *buf, size_t size)
{
	char p[PATH_MAX];

	return read_word(pathf(p, "%s/release", top), buf, size);
}

static void write_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	if (!f || fputs(text, f) < 0 || fclose(f) != 0)
		die("cannot write %s", path);
}

/* The number a file holds, or 0. */
static long read_number(const char *path)
{
	char line[64];

	return read_word(path, line, sizeof(line)) ? atol(line) : 0;
}

static void check_name(const char *name)
{
	if (!*name || strchr(name, '/') || name[0] == '.')
		die("bad package name: %s", name);
}

static void recipe_version(const char *name, char *ver, size_t size)
{
	char p[PATH_MAX];

	check_name(name);
	pathf(p, "%s/%s", repo, name);
	if (!exists(p))
		die("%s: no recipe in %s", name, repo);
	if (!read_word(pathf(p, "%s/%s/version", repo, name), ver, size))
		die("%s: recipe has no version", name);
}

static int installed_version(const char *name, char *ver, size_t size)
{
	char p[PATH_MAX];

	return read_word(pathf(p, "%s/%s/version", db, name), ver, size);
}

static struct list names_in(const char *dir, const char *file)
{
	char p[PATH_MAX];
	struct list l = read_lines(pathf(p, "%s/%s", dir, file));
	size_t i, j = 0;

	for (i = 0; i < l.n; i++) {
		char *s = clean(l.v[i]);

		if (*s) {
			memmove(l.v[i], s, strlen(s) + 1);
			l.v[j++] = l.v[i];
		} else {
			free(l.v[i]);
		}
	}
	l.n = j;
	return l;
}

static struct list depends_of(const char *dir)
{
	return names_in(dir, "depends");
}

/*
 * Builds use the tools of the running system, whatever KPM_ROOT says, so
 * that is where they must be. The tests have no system but their root.
 */
static void check_tools(const char *name, const char *rdir)
{
#ifdef KPM_TEST
	const char *sys = db;
#else
	const char *sys = "/" NEWDB;
#endif
	struct list tools = names_in(rdir, "makedepends");
	char p[PATH_MAX];
	size_t i;

	for (i = 0; i < tools.n; i++)
		if (!exists(pathf(p, "%s/%s", sys, tools.v[i])))
			die("%s: needs %s to build: kpm install it first",
			    name, tools.v[i]);
	free_list(&tools);
}

static int is_archive(const char *f)
{
	static const char *ext[] = { ".tar", ".tar.gz", ".tgz", ".tar.xz",
		".txz", ".tar.bz2", ".tbz2", ".tar.zst", ".tar.lz", NULL };
	size_t n = strlen(f), e;
	int i;

	for (i = 0; ext[i]; i++) {
		e = strlen(ext[i]);
		if (n > e && strcmp(f + n - e, ext[i]) == 0)
			return 1;
	}
	return 0;
}

/* Does the file have this sum? 32 digits are md5, 64 are sha256. */
static int sum_ok(const char *file, const char *want)
{
	char tmp[PATH_MAX], sum[PATH_MAX] = "";
	size_t len = strlen(want);
	char *argv[] = { len == 64 ? "sha256sum" : "md5sum", (char *)file, NULL };
	int ok;

	pathf(tmp, "%s.sum", file);
	ok = run(NULL, tmp, argv) && read_word(tmp, sum, sizeof(sum));
	unlink(tmp);
	return ok && strncmp(sum, want, len) == 0 && sum[len] == ' ';
}

/*
 * Get one source and put it in src/: a file kept in the recipe, or a
 * download (skipped if already cached with the right sum).
 */
static void get_source(const char *name, const char *rdir, char *line,
		       const char *src)
{
	char dir[PATH_MAX], file[PATH_MAX], *url, *sum, *opt, *base;

	url = strtok(line, " \t");
	sum = strtok(NULL, " \t");
	opt = strtok(NULL, " \t");
	if (!url)
		die("%s: empty source line", name);
	if (opt && strcmp(opt, "keep") != 0)
		die("%s: unknown word in source: %s", name, opt);
	base = strrchr(url, '/');
	base = base && base[1] ? base + 1 : url;

	if (!strstr(url, "://")) {
		if (url[0] == '/' || strstr(url, ".."))
			die("%s: local source must be inside the recipe: %s",
			    name, url);
		pathf(file, "%s/%s", rdir, url);
		if (!exists(file))
			die("%s: missing %s", name, file);
	} else {
		char *argv[] = { NCP, "-q", "-o", file, url, NULL };

		if (!sum || (strlen(sum) != 32 && strlen(sum) != 64))
			die("%s: bad source line (want: url sum)", name);
		mkdirs(pathf(dir, "%s/src/%s", cache, name));
		pathf(file, "%s/%s", dir, base);
		if (!exists(file) || !sum_ok(file, sum)) {
			msg("%s: downloading %s", name, base);
			if (!run(NULL, NULL, argv))
				die("%s: download failed: %s", name, url);
			if (!sum_ok(file, sum)) {
				unlink(file);
				die("%s: wrong sum for %s", name, base);
			}
		}
	}

	if (is_archive(base) && !opt) {
		char *argv[] = { "tar", "-xf", file, "-C", (char *)src,
			"--strip-components=1", NULL };

		if (!run(NULL, NULL, argv))
			die("%s: cannot unpack %s", name, base);
	} else {
		char *argv[] = { "cp", file, (char *)src, NULL };

		if (!run(NULL, NULL, argv))
			die("%s: cannot copy %s", name, base);
	}
}

/* ---- Sets of strings ------------------------------------------------ */

struct set {
	const char **v;
	size_t size, n;
};

static size_t hash(const char *s)
{
	size_t h = 5381;

	while (*s)
		h = h * 33 + (unsigned char)*s++;
	return h;
}

static int in_set(const struct set *t, const char *s)
{
	size_t i;

	if (!t->size)
		return 0;
	for (i = hash(s) % t->size; t->v[i]; i = (i + 1) % t->size)
		if (strcmp(t->v[i], s) == 0)
			return 1;
	return 0;
}

/* The string is not copied: it must outlive the set. */
static void put(struct set *t, const char *s)
{
	size_t i;

	if (in_set(t, s))
		return;
	if (2 * (t->n + 1) > t->size) {
		struct set big = { NULL, t->size ? 2 * t->size : 1024, 0 };

		big.v = xmalloc(big.size * sizeof(*big.v));
		memset(big.v, 0, big.size * sizeof(*big.v));
		for (i = 0; i < t->size; i++)
			if (t->v[i])
				put(&big, t->v[i]);
		free(t->v);
		*t = big;
	}
	for (i = hash(s) % t->size; t->v[i]; i = (i + 1) % t->size)
		;
	t->v[i] = s;
	t->n++;
}

static void put_all(struct set *t, const struct list *l)
{
	size_t i;

	for (i = 0; i < l->n; i++)
		put(t, l->v[i]);
}

/* ---- Building ------------------------------------------------------- */

static void pkg_path(char *buf, const char *name, const char *ver)
{
	pathf(buf, "%s/pkg/%s-%s.tar.zst", cache, name, ver);
}

/* Bytes in the regular files under dir. */
static long long tree_size(const char *dir)
{
	char p[PATH_MAX];
	struct dirent *de;
	struct stat st;
	long long sum = 0;
	DIR *d = opendir(dir);

	if (!d)
		die("%s: %s", dir, strerror(errno));
	while ((de = readdir(d))) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		pathf(p, "%s/%s", dir, de->d_name);
		if (lstat(p, &st) < 0)
			die("%s: %s", p, strerror(errno));
		if (S_ISDIR(st.st_mode))
			sum += tree_size(p);
		else if (S_ISREG(st.st_mode))
			sum += st.st_size;
	}
	closedir(d);
	return sum;
}

/*
 * Remove debugging symbols. Not from kernel or GRUB modules, which need
 * theirs, nor from /usr/share, where an ELF file is data (firmware). The
 * mode is put back because writing to a file clears its setuid bit.
 */
static const char strip_script[] =
	"cd \"$1\"; find . \\( -path ./usr/lib/modules -o -path ./usr/lib/grub"
	" -o -path ./usr/lib/firmware -o -path ./usr/share -o -path ./boot \\)"
	" -prune -o -type f -exec sh -c '"
	"for f; do"
	" case $f in *.a) ;; *)"
	" [ \"$(head -c 4 \"$f\" | od -An -tx1 | tr -d \" \")\" = 7f454c46 ]"
	" || continue ;; esac;"
	" m=$(stat -c %a \"$f\"); strip --strip-debug \"$f\" 2>/dev/null || :;"
	" chmod $m \"$f\";"
	"done' sh {} +";

static void build(const char *name)
{
	static const char *meta[] = { "version", "depends", "post-install",
		"keep-old", NULL };
	char ver[256], rdir[PATH_MAX], work[PATH_MAX], src[PATH_MAX];
	char dest[PATH_MAX], script[PATH_MAX], pkg[PATH_MAX], p[PATH_MAX];
	char part[PATH_MAX], num[32];
	struct list sources;
	size_t i;

	recipe_version(name, ver, sizeof(ver));
	pathf(rdir, "%s/%s", repo, name);
	pathf(script, "%s/build", rdir);
	if (!exists(script))
		die("%s: recipe has no build script", name);
	check_tools(name, rdir);

	msg("%s %s: building", name, ver);
	pathf(work, "%s/build/%s", cache, name);
	rmrf(work);
	mkdirs(pathf(src, "%s/src", work));
	mkdirs(pathf(dest, "%s/pkg", work));

	sources = read_lines(pathf(p, "%s/source", rdir));
	for (i = 0; i < sources.n; i++) {
		char *s = clean(sources.v[i]);

		if (*s)
			get_source(name, rdir, s, src);
	}
	free_list(&sources);

	{
		char *argv[] = { "sh", "-e", script, dest, NULL };

		if (!run(src, NULL, argv))
			die("%s: build failed (left in %s)", name, work);
	}
	if (!exists(pathf(p, "%s/no-strip", rdir))) {
		char *argv[] = { "sh", "-ec", (char *)strip_script, "sh", dest, NULL };

		if (!run(NULL, NULL, argv))
			die("%s: cannot strip", name);
	}

	snprintf(num, sizeof(num), "%lld\n", tree_size(dest));
	mkdirs(pathf(p, "%s/.kpm", dest));
	write_file(pathf(p, "%s/.kpm/size", dest), num);
	for (i = 0; meta[i]; i++) {
		char *argv[] = { "cp", script, p, NULL };

		pathf(script, "%s/%s", rdir, meta[i]);
		pathf(p, "%s/.kpm/%s", dest, meta[i]);
		if (exists(script) && !run(NULL, NULL, argv))
			die("%s: cannot copy %s", name, script);
	}

	mkdirs(pathf(p, "%s/pkg", cache));
	pkg_path(pkg, name, ver);
	pathf(part, "%s.part", pkg);
	{
		char *argv[] = { "tar", "--owner=0", "--group=0",
			"--numeric-owner", "--sort=name", "-I", "zstd -q -15 -T0",
			"-cf", part, "-C", dest, ".", NULL };

		if (!run(NULL, NULL, argv) || rename(part, pkg) < 0)
			die("%s: cannot pack %s", name, pkg);
	}
	rmrf(work);
	msg("%s %s: built %s", name, ver, pkg);
}

/* ---- Changing the system -------------------------------------------- */

/*
 * What top/txn holds:
 *
 *   state     "commit": the plan is complete, put things in place
 *             "post": all in place, run the post-install scripts
 *             "undo": put back/ in place again
 *             no such file: nothing has been touched yet
 *   new/      the unpacked packages, one directory each
 *   meta/     their .kpm directories
 *   db/       the new files of the database
 *   plan      one step per line, fields separated by tabs:
 *               D mode uid gid path   make a directory
 *               F source path         rename a file into place
 *               R path                remove a file
 *               r path                remove a directory, if empty
 *   pkgs      "name old-version" of the packages, for post-install
 *   back/     hard links to all that goes away, and its own plan:
 *               s path                saved: put it back
 *               a path                was not there: remove it
 *               n path                directory was not there
 *               d mode uid gid path   directory may be gone: make it
 *
 * Every step can be repeated, so a plan cut short is just run again.
 * After an update back/ stays in top/back, for "kpm back".
 */

struct pkg {
	char *name;
	char *ver;
	char *file;      /* the tarball */
	const char *sum; /* from the index; NULL if built here */
	int local;       /* built here because the user said so */
};

struct pkgs {
	struct pkg *v;
	size_t n;
};

static void add_pkg(struct pkgs *l, const char *name, const char *ver,
		    const char *file, const char *sum, int local)
{
	struct pkg *p;

	l->v = realloc(l->v, (l->n + 1) * sizeof(*l->v));
	if (!l->v)
		die("out of memory");
	p = &l->v[l->n++];
	p->name = xstrdup(name);
	p->ver = xstrdup(ver);
	p->file = xstrdup(file);
	p->sum = sum;
	p->local = local;
}

static FILE *plan, *undo;
static struct set saved; /* paths that already have a line in undo */

/* The files of the database, one set per package. */
static const char *dbfiles[] = { "version", "depends", "files", "etc", "sum",
	"origin", "keep-old", "old", NULL };

/* Is it a directory, or a link to one? */
static int is_dir(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void sync_all(void)
{
	int fd = open(top, O_RDONLY | O_DIRECTORY);

	if (fd < 0 || syncfs(fd) < 0)
		die("cannot sync the disk: %s", strerror(errno));
	close(fd);
	if (is_dir(pathf((char[PATH_MAX]){ 0 }, "%s/boot", root)))
		sync(); /* it may be another disk */
}

/* /opt may be another disk than the database. */
static void sync_all_capsules(void)
{
	int fd = open(capsuledir, O_RDONLY | O_DIRECTORY);

	if (fd >= 0) {
		if (syncfs(fd) < 0)
			die("cannot sync the disk: %s", strerror(errno));
		close(fd);
	}
}

/* Replace a small file in one go and wait until it is on the disk. */
static void write_safe(const char *path, const char *text)
{
	char tmp[PATH_MAX];
	int fd;
	size_t n = strlen(text);

	pathf(tmp, "%s.tmp", path);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write(fd, text, n) != (ssize_t)n || fsync(fd) < 0 ||
	    close(fd) < 0 || rename(tmp, path) < 0)
		die("cannot write %s: %s", path, strerror(errno));
	sync_all();
}

/*
 * The number of this update: the system and the capsules it changes keep it,
 * so that "kpm back" knows what the last one changed.
 */
static long this_update(void)
{
	char p[PATH_MAX], s[32];

	if (!update_id) {
		pathf(p, "%s/update", top);
		update_id = read_number(p) + 1;
		snprintf(s, sizeof(s), "%ld\n", update_id);
		write_safe(p, s);
	}
	return update_id;
}

static void set_state(const char *s)
{
	char p[PATH_MAX];

	write_safe(pathf(p, "%s/state", txn), s);
}

/* Copy a file or link with its owner, mode and times. */
static int copy_file(const char *from, const char *to)
{
	char buf[65536];
	struct stat st;
	struct timespec ts[2];
	ssize_t n = 0;
	int in, out, ok;

	if (lstat(from, &st) < 0)
		return 0;
	unlink(to);
	if (S_ISLNK(st.st_mode)) {
		n = readlink(from, buf, sizeof(buf) - 1);
		if (n < 0)
			return 0;
		buf[n] = '\0';
		return symlink(buf, to) == 0;
	}
	in = open(from, O_RDONLY);
	out = open(to, O_WRONLY | O_CREAT | O_EXCL, 0600);
	ok = in >= 0 && out >= 0;
	while (ok && (n = read(in, buf, sizeof(buf))) > 0)
		ok = write(out, buf, (size_t)n) == n;
	ts[0] = st.st_atim;
	ts[1] = st.st_mtim;
	ok = ok && n == 0 && (fchown(out, st.st_uid, st.st_gid) == 0 ||
			      geteuid() != 0) &&
	     fchmod(out, st.st_mode & 07777) == 0 &&
	     futimens(out, ts) == 0 && fsync(out) == 0;
	if (in >= 0)
		close(in);
	if (out >= 0 && close(out) < 0)
		ok = 0;
	return ok;
}

/* rename(2), also between disks. A missing source was moved already. */
static void move(const char *from, const char *to)
{
	char tmp[PATH_MAX];

	if (!exists(from))
		return;
	if (rename(from, to) < 0) {
		pathf(tmp, "%s.kpm-tmp", to);
		if (errno != EXDEV || !copy_file(from, tmp) || rename(tmp, to) < 0)
			die("%s: %s (\"kpm resume\" tries again, \"kpm back\" undoes it)",
			    to, strerror(errno));
	}
	/* Two names of the same file: rename does nothing and leaves both. */
	unlink(from);
}

/* The directory a path is in must exist under dir. */
static void mkparent(const char *path)
{
	char p[PATH_MAX], *s;

	pathf(p, "%s", path);
	s = strrchr(p, '/');
	if (s && s != p) {
		*s = '\0';
		mkdirs(p);
	}
}

/* Keep what is at path now, so that it can be put back. */
static void save(const char *path)
{
	char from[PATH_MAX], to[PATH_MAX];

	if (in_set(&saved, path))
		return;
	put(&saved, xstrdup(path));
	pathf(from, "%s/%s", root, path);
	if (!exists(from)) {
		fprintf(undo, "a\t%s\n", path);
		return;
	}
	mkparent(pathf(to, "%s/back/files/%s", txn, path));
	if (linkat(AT_FDCWD, from, AT_FDCWD, to, 0) < 0 && !copy_file(from, to))
		die("cannot save %s: %s", from, strerror(errno));
	fprintf(undo, "s\t%s\n", path);
}

static void plan_file(const char *src, const char *path)
{
	save(path);
	fprintf(plan, "F\t%s\t%s\n", src, path);
}

static void plan_dir(const struct stat *st, const char *path)
{
	char p[PATH_MAX];

	if (in_set(&saved, path) || is_dir(pathf(p, "%s/%s", root, path)))
		return;
	if (exists(p))
		die("%s is not a directory, and a package wants one there", p);
	put(&saved, xstrdup(path));
	fprintf(plan, "D\t%o\t%u\t%u\t%s\n", (unsigned)st->st_mode & 07777,
		(unsigned)st->st_uid, (unsigned)st->st_gid, path);
	fprintf(undo, "n\t%s\n", path);
}

static void plan_remove(const char *path)
{
	char p[PATH_MAX];

	if (!exists(pathf(p, "%s/%s", root, path)))
		return;
	save(path);
	fprintf(plan, "R\t%s\n", path);
}

/* What a file is: its sha256, or where a link points. */
static void print_of(const char *path, char *buf, size_t size)
{
	static char tmp[PATH_MAX];
	char line[PATH_MAX], *argv[] = { "sha256sum", (char *)path, NULL };
	struct stat st;
	size_t len;
	ssize_t n;

	snprintf(buf, size, "?");
	if (lstat(path, &st) < 0)
		return;
	if (S_ISLNK(st.st_mode)) {
		n = readlink(path, line, sizeof(line) - 1);
		line[n < 0 ? 0 : n] = '\0';
		len = strlen(line);
		if (len + 4 > size)
			die("%s: link too long", path);
		memcpy(buf, "-> ", 3);
		memcpy(buf + 3, line, len + 1);
		return;
	}
	pathf(tmp, "%s/sum.tmp", txn);
	if (!S_ISREG(st.st_mode))
		return;
	if (!run(NULL, tmp, argv) || !read_word(tmp, line, sizeof(line)))
		die("cannot read %s", path);
	snprintf(buf, size, "%.64s", line[0] == '\\' ? line + 1 : line);
}

/* The print kept in a package's "etc" list, or NULL. */
static const char *old_print(const struct list *etc, const char *path)
{
	size_t i;

	for (i = 0; i < etc->n; i++) {
		char *t = strchr(etc->v[i], '\t');

		if (t && strcmp(t + 1, path) == 0) {
			static char buf[PATH_MAX];

			snprintf(buf, sizeof(buf), "%.*s", (int)(t - etc->v[i]),
				 etc->v[i]);
			return buf;
		}
	}
	return NULL;
}

/*
 * A file under /etc belongs to the user once they change it. Replace it
 * only if it is as the package before left it; if both the user and the
 * package changed it, put the new one next to it as <file>.new. One the
 * user deleted stays deleted.
 */
static void plan_etc(const char *name, const char *src, const char *path,
		     int had, const struct list *oldetc, FILE *etc)
{
	char p[PATH_MAX], next[PATH_MAX], now[PATH_MAX], q[PATH_MAX];
	const char *old = old_print(oldetc, path);

	print_of(pathf(p, "%s/%s", txn, src), next, sizeof(next));
	fprintf(etc, "%s\t%s\n", next, path);
	if (!exists(pathf(p, "%s/%s", root, path))) {
		if (!had)
			plan_file(src, path);
		return;
	}
	print_of(p, now, sizeof(now));
	if (strcmp(now, next) == 0 || (old && strcmp(old, next) == 0))
		return;
	if (old && strcmp(old, now) == 0) {
		plan_file(src, path);
		return;
	}
	plan_file(src, pathf(q, "%s.new", path));
	msg("%s: kept /%s, new version in /%s.new", name, path, path);
}

/* List what is under txn/new/<name>/<rel>, in the way of tar -t. */
static void walk(const char *name, const char *rel, struct list *l)
{
	char p[PATH_MAX], e[PATH_MAX];
	struct dirent **de;
	struct stat st;
	int i, n;

	n = scandir(pathf(p, "%s/new/%s/%s", txn, name, rel), &de, NULL, alphasort);
	if (n < 0)
		die("%s: %s", p, strerror(errno));
	for (i = 0; i < n; i++) {
		const char *f = de[i]->d_name;

		if (strcmp(f, ".") == 0 || strcmp(f, "..") == 0) {
			free(de[i]);
			continue;
		}
		if (strpbrk(f, "\t\n"))
			die("%s: bad file name: %s", name, f);
		pathf(e, "%s%s", rel, f);
		if (lstat(pathf(p, "%s/new/%s/%s", txn, name, e), &st) < 0)
			die("%s: %s", p, strerror(errno));
		if (S_ISDIR(st.st_mode)) {
			pathf(e, "%s%s/", rel, f);
			add(l, pathf(p, "./%s", e));
			walk(name, e, l);
		} else {
			add(l, pathf(p, "./%s", e));
		}
		free(de[i]);
	}
	free(de);
}

static void write_list(const char *path, const struct list *l)
{
	FILE *f = fopen(path, "w");
	size_t i;

	for (i = 0; f && i < l->n; i++)
		fprintf(f, "%s\n", l->v[i]);
	if (!f || fclose(f) != 0)
		die("cannot write %s", path);
}

/* Unpack a package into txn/new and txn/meta. */
static void stage(const struct pkg *k)
{
	char dir[PATH_MAX], p[PATH_MAX], q[PATH_MAX], name[256];
	char *argv[] = { "tar", "-I", "zstd -q", "-xpf", k->file, "-C", dir, NULL };

	mkdirs(pathf(dir, "%s/new/%s", txn, k->name));
	if (!run(NULL, NULL, argv))
		die("%s: cannot unpack %s", k->name, k->file);
	pathf(p, "%s/.kpm", dir);
	pathf(q, "%s/meta/%s", txn, k->name);
	if (rename(p, q) < 0)
		die("%s: not a kpm package: %s", k->name, k->file);
	if (!read_word(pathf(p, "%s/version", q), name, sizeof(name)) ||
	    strcmp(name, k->ver) != 0)
		die("%s: %s is not version %s", k->name, k->file, k->ver);
}

/* Plan the new files of one package. files: what it has now. */
static void plan_pkg(const struct pkg *k, struct list *files)
{
	char src[PATH_MAX], p[PATH_MAX], q[PATH_MAX];
	struct list oldetc = read_lines(pathf(p, "%s/%s/etc", db, k->name));
	struct list had = read_lines(pathf(p, "%s/%s/files", db, k->name));
	struct set hadset = { NULL, 0, 0 };
	struct stat st;
	FILE *etc;
	size_t i;

	put_all(&hadset, &had);
	mkdirs(pathf(p, "%s/db/%s", txn, k->name));
	etc = fopen(pathf(p, "%s/db/%s/etc", txn, k->name), "w");
	if (!etc)
		die("cannot write %s", p);
	for (i = 0; i < files->n; i++) {
		const char *e = files->v[i] + 2;
		size_t n = strlen(e);

		pathf(src, "new/%s/%s", k->name, e);
		if (e[n - 1] == '/') {
			if (lstat(pathf(p, "%s/%s", txn, src), &st) < 0)
				die("%s: %s", p, strerror(errno));
			pathf(q, "%.*s", (int)n - 1, e);
			plan_dir(&st, q);
			continue;
		}
		if (lstat(pathf(p, "%s/%s", root, e), &st) == 0 &&
		    S_ISDIR(st.st_mode))
			die("%s: %s is a directory here and a file in the package",
			    k->name, p);
		if (strncmp(e, "etc/", 4) == 0)
			plan_etc(k->name, src, e, in_set(&hadset, files->v[i]),
				 &oldetc, etc);
		else
			plan_file(src, e);
	}
	if (fclose(etc) != 0)
		die("cannot write the list of /etc files");
	free(hadset.v);
	free_list(&had);
	free_list(&oldetc);
}

/* Plan the end of the files in l that neither set has. */
static void plan_gone(const struct list *l, const struct list *etc,
		      const struct set *a, const struct set *b)
{
	char p[PATH_MAX], q[PATH_MAX], now[PATH_MAX];
	struct stat st;
	size_t i, n;

	for (i = l->n; i-- > 0;) {
		const char *e = l->v[i];

		if (in_set(a, e) || in_set(b, e))
			continue;
		e += strncmp(e, "./", 2) == 0 ? 2 : 0;
		n = strlen(e);
		if (n == 0 || strcmp(e, ".") == 0)
			continue;
		pathf(q, "%.*s", (int)(e[n - 1] == '/' ? n - 1 : n), e);
		if (lstat(pathf(p, "%s/%s", root, q), &st) < 0)
			continue;
		if (S_ISDIR(st.st_mode)) {
			fprintf(plan, "r\t%s\n", q);
			fprintf(undo, "d\t%o\t%u\t%u\t%s\n",
				(unsigned)st.st_mode & 07777, (unsigned)st.st_uid,
				(unsigned)st.st_gid, q);
			continue;
		}
		if (e[n - 1] == '/')
			continue; /* now a link to a directory: not ours */
		if (strncmp(q, "etc/", 4) == 0 && old_print(etc, q)) {
			print_of(p, now, sizeof(now));
			if (strcmp(now, old_print(etc, q)) != 0) {
				msg("kept /%s: you changed it", q);
				continue;
			}
		}
		plan_remove(q);
	}
}

/* Plan the database entry of a package; k is NULL if it goes away. */
static void plan_db(const char *name, const struct pkg *k)
{
	char p[PATH_MAX], src[PATH_MAX], dst[PATH_MAX];
	struct stat st;
	int i;

	pathf(dst, NEWDB "/%s", name);
	if (k) {
		pathf(p, "%s/db/%s", txn, name);
		if (stat(p, &st) < 0)
			die("%s: %s", p, strerror(errno));
		plan_dir(&st, dst);
	}
	for (i = 0; dbfiles[i]; i++) {
		pathf(src, "db/%s/%s", name, dbfiles[i]);
		pathf(dst, NEWDB "/%s/%s", name, dbfiles[i]);
		if (k && exists(pathf(p, "%s/%s", txn, src)))
			plan_file(src, dst);
		else
			plan_remove(dst);
	}
	if (!k) {
		pathf(dst, NEWDB "/%s", name);
		if (stat(pathf(p, "%s/%s", root, dst), &st) == 0) {
			fprintf(plan, "r\t%s\n", dst);
			fprintf(undo, "d\t%o\t%u\t%u\t%s\n",
				(unsigned)st.st_mode & 07777, (unsigned)st.st_uid,
				(unsigned)st.st_gid, dst);
		}
	}
}

/* Split a plan line at its tabs; returns the number of fields. */
static int fields(char *line, char *f[5])
{
	int n = 0;

	while (n < 5) {
		f[n++] = line;
		line = strchr(line, '\t');
		if (!line)
			break;
		*line++ = '\0';
	}
	return n;
}

static void make_dir(char *const f[5], const char *path)
{
	mode_t mode = (mode_t)strtoul(f[1], NULL, 8);

	if (mkdir(path, 0700) < 0) {
		if (errno == EEXIST)
			return; /* someone's already: leave its mode alone */
		die("mkdir %s: %s", path, strerror(errno));
	}
	if ((chown(path, (uid_t)strtoul(f[2], NULL, 10),
		   (gid_t)strtoul(f[3], NULL, 10)) < 0 && geteuid() == 0) ||
	    chmod(path, mode) < 0)
		die("%s: %s", path, strerror(errno));
}

#ifdef KPM_TEST
/* For the tests: die as in a power cut after $KPM_CRASH steps. */
static void step(void)
{
	static long left = -1;
	const char *s = getenv("KPM_CRASH");

	if (!s)
		return;
	if (left < 0)
		left = atol(s);
	if (left-- == 0)
		_exit(99);
}
#else
#define step()
#endif

static void drop(const char *path)
{
	if (unlink(path) < 0 && errno != ENOENT && errno != ENOTDIR)
		die("%s: %s", path, strerror(errno));
}

/* From here to the end no other program may run: libc is changing. */
static void apply(void)
{
	char p[PATH_MAX], q[PATH_MAX], *f[5];
	struct list l = read_lines(pathf(p, "%s/plan", txn));
	size_t i;

	for (i = 0; i < l.n; i++) {
		step();
		switch (*l.v[i]) {
		case 'D':
			if (fields(l.v[i], f) == 5)
				make_dir(f, pathf(p, "%s/%s", root, f[4]));
			break;
		case 'F':
			if (fields(l.v[i], f) == 3)
				move(pathf(p, "%s/%s", txn, f[1]),
				     pathf(q, "%s/%s", root, f[2]));
			break;
		case 'R':
			drop(pathf(p, "%s/%s", root, l.v[i] + 2));
			break;
		case 'r':
			rmdir(pathf(p, "%s/%s", root, l.v[i] + 2));
			break;
		}
	}
	free_list(&l);
	set_state("post\n");
}

static void ldconfig(void)
{
	char p[PATH_MAX];
	char *here[] = { "/usr/sbin/ldconfig", NULL };
	char *there[] = { "/usr/sbin/ldconfig", "-r", (char *)root, NULL };

	/* The one of the running system: it is static and knows -r. */
	if (geteuid() == 0 && exists(here[0]) &&
	    exists(pathf(p, "%s/etc/ld.so.conf", root)))
		run("/", NULL, *root ? there : here);
}

/* Run the post-install scripts, then clean up. */
static void post(void)
{
	char p[PATH_MAX], q[PATH_MAX];
	struct list l = read_lines(pathf(p, "%s/pkgs", txn));
	size_t i;

	ldconfig();
	for (i = 0; i < l.n; i++) {
		char *argv[] = { "sh", "-e", p, NULL };
		char *old = strchr(l.v[i], ' ');

		if (!old)
			continue;
		*old++ = '\0';
		if (!exists(pathf(p, "%s/meta/%s/post-install", txn, l.v[i])))
			continue;
		if (*root) {
			msg("%s: not running post-install (KPM_ROOT is set)", l.v[i]);
			continue;
		}
		setenv("KPM_OLD", old, 1);
		if (!run("/", NULL, argv)) {
			fprintf(stderr, "kpm: %s: post-install failed\n", l.v[i]);
			failed = 1;
		}
	}
	free_list(&l);

	pathf(p, "%s/back", txn);
	pathf(q, "%s/back", top);
	if (exists(p) && exists(pathf(q, "%s/save", txn))) {
		pathf(q, "%s/back", top);
		rmrf(q);
		if (rename(p, q) < 0)
			die("%s: %s", q, strerror(errno));
	}
	sync_all();
	rmrf(txn);
}

/* Put back what the last change replaced. */
static void unapply(void)
{
	char p[PATH_MAX], q[PATH_MAX], *f[5];
	struct list l;
	size_t i;

	pathf(p, "%s/back", txn);
	pathf(q, "%s/back", top);
	if (!exists(p) && rename(q, p) < 0)
		die("%s: %s", q, strerror(errno));

	l = read_lines(pathf(p, "%s/back/plan", txn));
	/* Directories first; they were listed from the inside out. */
	for (i = l.n; i-- > 0;)
		if (*l.v[i] == 'd') {
			char *copy = xstrdup(l.v[i]);

			step();
			if (fields(copy, f) == 5)
				make_dir(f, pathf(p, "%s/%s", root, f[4]));
			free(copy);
		}
	for (i = 0; i < l.n; i++)
		if (*l.v[i] == 's') {
			step();
			move(pathf(p, "%s/back/files/%s", txn, l.v[i] + 2),
			     pathf(q, "%s/%s", root, l.v[i] + 2));
		}
	for (i = l.n; i-- > 0;) {
		step();
		if (*l.v[i] == 'a')
			drop(pathf(p, "%s/%s", root, l.v[i] + 2));
		else if (*l.v[i] == 'n')
			rmdir(pathf(p, "%s/%s", root, l.v[i] + 2));
	}
	free_list(&l);
	sync_all();
	ldconfig();
	rmrf(txn);
	msg("back to how it was before the last change");
}

/* 'c'ommit, 'p'ost, 'u'ndo, 0: prepared at most, -1: no change open. */
static int state(void)
{
	char p[PATH_MAX], s[32];

	if (!exists(txn))
		return -1;
	return read_word(pathf(p, "%s/state", txn), s, sizeof(s)) ? s[0] : 0;
}

/* Ctrl-C, a closed terminal or a lost ssh must not stop it halfway. */
static void ignore_signals(void)
{
	signal(SIGINT, SIG_IGN);
	signal(SIGTERM, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);
}

/* The programs of the next build would inherit that. */
static void heed_signals(void)
{
	signal(SIGINT, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
	signal(SIGHUP, SIG_DFL);
	signal(SIGPIPE, SIG_DFL);
}

/* Finish what an earlier run left half done. */
static void resume(void)
{
	int s = state();

	if (s == 0)
		rmrf(txn);
	if (s <= 0)
		return;
	ignore_signals();
	msg("finishing the change that was cut short");
	if (s == 'u') {
		unapply();
		heed_signals();
		return;
	}
	if (s == 'c')
		apply();
	post();
	heed_signals();
}

static int back_capsules(long id);

static void go_back(void)
{
	char p[PATH_MAX];
	int s = state(), system = 1, n = 0;
	long id;

	if (s == 0)
		rmrf(txn);
	if (s <= 0) {
		/* Only what the last update changed. */
		id = read_number(pathf(p, "%s/update", top));
		if (id) {
			n = back_capsules(id);
			system = read_number(pathf(p, "%s/back/id", top)) == id;
		}
		if (!system || !exists(pathf(p, "%s/back", top))) {
			if (!n)
				die("nothing to go back to");
			return;
		}
		mkdirs(txn);
	}
	ignore_signals();
	set_state("undo\n");
	unapply();
}

/* Call fn for every installed package, in name order. */
static void each_installed(void (*fn)(const char *))
{
	struct dirent **names;
	int i, n = scandir(db, &names, NULL, alphasort);

	for (i = 0; i < n; i++) {
		if (names[i]->d_name[0] != '.')
			fn(names[i]->d_name);
		free(names[i]);
	}
	if (n >= 0)
		free(names);
}

static int in_pkgs(const struct pkgs *l, const char *name)
{
	size_t i;

	for (i = 0; l && i < l->n; i++)
		if (strcmp(l->v[i].name, name) == 0)
			return 1;
	return 0;
}

/*
 * Install the packages in and remove those in out, all or nothing.
 * release: the Kosmos version this makes the system, or NULL. keep: this
 * is what "kpm back" will undo from now on.
 */
static void change(const struct pkgs *in, const struct list *out,
		   const char *release, int keep)
{
	char p[PATH_MAX], q[PATH_MAX], old[256];
	struct list *new, *now, names = { NULL, 0 };
	struct set fresh = { NULL, 0, 0 }, others = { NULL, 0, 0 };
	struct dirent *de;
	FILE *f;
	DIR *d;
	size_t i, j, n = in ? in->n : 0;

	mkdirs(txn);
	if (chmod(txn, 0700) < 0)
		die("%s: %s", txn, strerror(errno));
	mkdirs(pathf(p, "%s/new", txn));
	mkdirs(pathf(p, "%s/meta", txn));
	mkdirs(pathf(p, "%s/db", txn));
	mkdirs(pathf(p, "%s/back/files", txn));
	plan = fopen(pathf(p, "%s/plan", txn), "w");
	undo = fopen(pathf(q, "%s/back/plan", txn), "w");
	f = fopen(pathf(p, "%s/pkgs", txn), "w");
	if (!plan || !undo || !f)
		die("cannot write in %s", txn);
	memset(&saved, 0, sizeof(saved));

	new = xmalloc((n + 1) * sizeof(*new));
	now = xmalloc((n + 1) * sizeof(*now));
	for (i = 0; i < n; i++) {
		const struct pkg *k = &in->v[i];

		if (!installed_version(k->name, old, sizeof(old)))
			old[0] = '\0';
		msg("%s %s: unpacking", k->name, k->ver);
		fprintf(f, "%s %s\n", k->name, old);
		stage(k);
		new[i].v = NULL;
		new[i].n = 0;
		walk(k->name, "", &new[i]);
		put_all(&fresh, &new[i]);
		now[i] = read_lines(pathf(p, "%s/%s/files", db, k->name));
	}
	if (fclose(f) != 0)
		die("cannot write in %s", txn);

	/* What everybody else has. */
	d = opendir(db);
	while (d && (de = readdir(d))) {
		struct list l;

		if (de->d_name[0] == '.' || in_pkgs(in, de->d_name) ||
		    (out && in_list(out, de->d_name)))
			continue;
		l = read_lines(pathf(p, "%s/%s/files", db, de->d_name));
		put_all(&others, &l);
		l = read_lines(pathf(p, "%s/%s/old", db, de->d_name));
		put_all(&others, &l);
	}
	if (d)
		closedir(d);

	for (i = 0; i < n; i++)
		plan_pkg(&in->v[i], &new[i]);
	for (i = 0; i < n; i++) {
		const struct pkg *k = &in->v[i];
		struct list etc = read_lines(pathf(p, "%s/%s/etc", db, k->name));
		struct list before = read_lines(pathf(p, "%s/%s/old", db, k->name));
		int same = installed_version(k->name, old, sizeof(old)) &&
			   strcmp(old, k->ver) == 0;

		if (exists(pathf(p, "%s/meta/%s/keep-old", txn, k->name))) {
			struct list stay = { NULL, 0 }, end = { NULL, 0 };

			/* Files of the version before stay, not older ones. */
			for (j = 0; j < now[i].n && !same; j++)
				if (!in_set(&fresh, now[i].v[j]) &&
				    !in_set(&others, now[i].v[j]))
					add(&stay, now[i].v[j]);
			for (j = 0; j < before.n && !same; j++)
				if (!in_list(&now[i], before.v[j]))
					add(&end, before.v[j]);
			if (same)
				stay = before;
			plan_gone(&end, &etc, &fresh, &others);
			write_list(pathf(p, "%s/db/%s/old", txn, k->name), &stay);
			write_file(pathf(p, "%s/db/%s/keep-old", txn, k->name), "");
		} else {
			plan_gone(&now[i], &etc, &fresh, &others);
			plan_gone(&before, &etc, &fresh, &others);
		}

		write_list(pathf(p, "%s/db/%s/files", txn, k->name), &new[i]);
		snprintf(old, sizeof(old), "%s\n", k->ver);
		write_file(pathf(p, "%s/db/%s/version", txn, k->name), old);
		names = depends_of(pathf(p, "%s/meta/%s", txn, k->name));
		if (names.n)
			write_list(pathf(p, "%s/db/%s/depends", txn, k->name), &names);
		if (k->sum) {
			snprintf(old, sizeof(old), "%s\n", k->sum);
			write_file(pathf(p, "%s/db/%s/sum", txn, k->name), old);
		}
		if (k->local) {
			/* With the release of now, for is_taken_over(). */
			char rel[64];

			snprintf(old, sizeof(old), "local\n");
			if (installed_release(rel, sizeof(rel)))
				snprintf(old, sizeof(old), "local %s\n", rel);
			write_file(pathf(p, "%s/db/%s/origin", txn, k->name), old);
		}
		plan_db(k->name, k);
	}
	for (i = 0; out && i < out->n; i++) {
		struct list etc = read_lines(pathf(p, "%s/%s/etc", db, out->v[i]));
		struct list l = read_lines(pathf(p, "%s/%s/files", db, out->v[i]));

		plan_gone(&l, &etc, &fresh, &others);
		l = read_lines(pathf(p, "%s/%s/old", db, out->v[i]));
		plan_gone(&l, &etc, &fresh, &others);
		plan_db(out->v[i], NULL);
	}
	if (release) {
		snprintf(old, sizeof(old), "%s\n", release);
		write_file(pathf(p, "%s/db/release", txn), old);
		plan_file("db/release", "var/db/kosmos/release");
	}
	if (keep) {
		write_file(pathf(p, "%s/save", txn), "");
		snprintf(old, sizeof(old), "%ld\n", this_update());
		write_file(pathf(p, "%s/back/id", txn), old);
	}
	if (fclose(plan) != 0 || fclose(undo) != 0)
		die("cannot write in %s", txn);

	sync_all();
	ignore_signals();
	set_state("commit\n");
	apply();
	post();
	heed_signals();
	for (i = 0; i < n; i++)
		msg("%s %s: installed", in->v[i].name, in->v[i].ver);
	for (i = 0; out && i < out->n; i++)
		msg("%s: removed", out->v[i]);
}

/* ---- Releases ------------------------------------------------------- */

/*
 * The index:
 *
 *   kosmos <version> <serial> <date>
 *   <name> <version> <release> <sha256> <size> <unpacked> <dep,dep|->
 *
 * serial goes up with every release: an older index is refused, so that
 * nobody can offer old packages with known holes. release says where the
 * file is: a small release points to the one before for the rest.
 */
struct entry {
	char *name, *ver, *rel, *sum, *deps;
	long long size, full;
};

static struct entry *idx;
static size_t nidx;
static char idx_ver[64];
static long idx_serial;

/* Fit for a file name and a URL. */
static void check_word(const char *s)
{
	if (!*s || *s == '.' || *s == '-' ||
	    s[strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
			"0123456789._+-")])
		die("bad word in the index: %s", s);
}

/* Read a verified index. Returns 0 if there is none. */
static int read_index(const char *path)
{
	struct list l = read_lines(path);
	size_t i;

	nidx = 0;
	if (!l.n)
		return 0;
	if (sscanf(l.v[0], "kosmos %63s %ld", idx_ver, &idx_serial) != 2)
		die("%s: not an index", path);
	check_word(idx_ver);
	idx = xmalloc(l.n * sizeof(*idx));
	for (i = 1; i < l.n; i++) {
		struct entry *e = &idx[nidx++];
		char *w[7];
		int n = 0;

		for (w[n] = strtok(l.v[i], " "); w[n] && n < 6;)
			w[++n] = strtok(NULL, " ");
		if (n != 6 || !w[6] || strlen(w[3]) != 64)
			die("%s: bad line %lu", path, (unsigned long)i + 1);
		check_word(w[0]);
		check_word(w[1]);
		check_word(w[2]);
		e->name = w[0];
		e->ver = w[1];
		e->rel = w[2];
		e->sum = w[3];
		e->size = atoll(w[4]);
		e->full = atoll(w[5]);
		e->deps = w[6];
	}
	return 1;
}

static struct entry *lookup(const char *name)
{
	size_t i;

	for (i = 0; i < nidx; i++)
		if (strcmp(idx[i].name, name) == 0)
			return &idx[i];
	return NULL;
}

/* Is sig the signature of file, made with the private half of pub? */
static int signed_by(const char *pub, const char *file, const char *sig)
{
	char *argv[] = { "openssl", "pkeyutl", "-verify", "-pubin", "-inkey",
		(char *)pub, "-rawin", "-in", (char *)file, "-sigfile",
		(char *)sig, NULL };

	return exists(pub) && run(NULL, "/dev/null", argv);
}

static int fetch(const char *what, const char *to, int fresh)
{
	char from[PATH_MAX], part[PATH_MAX];
	/* A progress bar for packages, not for the few bytes of an index. */
	int bar = isatty(2) && strstr(what, ".tar.zst") != NULL;
	char *argv[] = { NCP, bar ? "-c" : "-cq", "-o", part, from, NULL };
	int i;

	pathf(from, "%s/%s", url_base, what);
	pathf(part, "%s.part", to);
	if (fresh)
		unlink(part);
	/* A release in a directory, such as the one of the install medium. */
	if (from[0] == '/') {
		char *cp[] = { "cp", "--", from, part, NULL };

		return run(NULL, NULL, cp) && rename(part, to) == 0;
	}
	for (i = 0; i < TRIES; i++) {
		if (i)
			sleep(2);
		if (run(NULL, NULL, argv))
			return rename(part, to) == 0;
	}
	return 0;
}

/* The number in the first line of a key file, "kosmos-key <n>"; or 0. */
static long key_number(const char *path)
{
	char line[128];
	long n;

	return read_word(path, line, sizeof(line)) &&
	       sscanf(line, "kosmos-key %ld", &n) == 1 ? n : 0;
}

/* The key in use: the one kpm came with, or a later one kept in top. */
static void stored_key(char *mine)
{
	char p[PATH_MAX];

	pathf(mine, "%s/key", top);
	if (key_number(pathf(p, "%s/key", keys)) >= key_number(mine))
		pathf(mine, "%s", p);
	if (!key_number(mine))
		die("no key in %s", keys);
}

/* Is sig the signature of file by the key in keyfile? Uses dir. */
static int signed_main(const char *dir, const char *keyfile, const char *file,
		       const char *sig)
{
	char p[PATH_MAX];
	struct list l = read_lines(keyfile);
	FILE *f;
	size_t i;

	/* Without its first line the key file is plain PEM. */
	f = fopen(pathf(p, "%s/main.pub", dir), "w");
	for (i = 1; f && i < l.n; i++)
		fprintf(f, "%s\n", l.v[i]);
	if (!f || fclose(f) != 0)
		die("cannot write %s", p);
	free_list(&l);
	return signed_by(p, file, sig);
}

/*
 * Get the index and check it. The main key may have changed: a new one
 * counts if the reserve key signed it and its number is higher. store:
 * remember it for the next time (root only).
 */
static void get_index(int store)
{
	static char dir[PATH_MAX], key[PATH_MAX], sig[PATH_MAX];
	char index[PATH_MAX], isig[PATH_MAX], mine[PATH_MAX], p[PATH_MAX];
	char tmp[] = "/tmp/kpm-XXXXXX", serial[64];
	long seen = 0;

	if (store) {
		mkdirs(pathf(dir, "%s/net", cache));
	} else {
		if (!mkdtemp(tmp))
			die("%s: %s", tmp, strerror(errno));
		pathf(dir, "%s", tmp);
	}
	pathf(index, "%s/index", dir);
	pathf(isig, "%s/index.sig", dir);
	pathf(key, "%s/key", dir);
	pathf(sig, "%s/key.sig", dir);
	if (!fetch("latest/download/key", key, 1) ||
	    !fetch("latest/download/key.sig", sig, 1) ||
	    !fetch("latest/download/index", index, 1) ||
	    !fetch("latest/download/index.sig", isig, 1))
		die("cannot get the index from %s", url_base);

	stored_key(mine);
	if (key_number(key) > key_number(mine)) {
		if (!signed_by(pathf(p, "%s/reserve.pub", keys), key, sig))
			die("the release has a new key, and it is not signed by "
			    "the reserve key: nothing done");
		msg("the main key is now number %ld", key_number(key));
		if (store) {
			char *argv[] = { "cp", key, mine, NULL };

			pathf(mine, "%s/key", top);
			if (!run(NULL, NULL, argv))
				die("cannot write %s", mine);
		} else {
			pathf(mine, "%s", key);
		}
	}

	if (!signed_main(dir, mine, index, isig))
		die("the index is not signed by the main key: nothing done");

	read_index(index);
	if (read_word(pathf(p, "%s/serial", top), serial, sizeof(serial)))
		seen = atol(serial);
	if (idx_serial < seen)
		die("the index is older than one seen before (%ld, had %ld): "
		    "nothing done", idx_serial, seen);
	if (store) {
		char *argv[] = { "cp", index, mine, NULL };

		pathf(mine, "%s/index", top);
		if (!run(NULL, NULL, argv))
			die("cannot write %s", mine);
		snprintf(serial, sizeof(serial), "%ld\n", idx_serial);
		write_safe(pathf(p, "%s/serial", top), serial);
	}
	rmrf(dir);
}

static void human(long long n, char *buf, size_t size)
{
	if (n < 1000000)
		snprintf(buf, size, "%lld kB", (n + 999) / 1000);
	else
		snprintf(buf, size, "%.1f MB", (double)n / 1e6);
}

/* Download the packages of a change (their sum says which) and do it. */
static void change_from_index(struct entry **e, size_t n, const char *release,
			      int keep)
{
	char dir[PATH_MAX], file[PATH_MAX], what[PATH_MAX], sz[32];
	struct pkgs in = { NULL, 0 };
	struct statvfs vfs;
	long long size = 0, full = 0;
	size_t i;

	for (i = 0; i < n; i++) {
		size += e[i]->size;
		full += e[i]->full;
	}
	mkdirs(pathf(dir, "%s/net", cache));
	if (statvfs(top, &vfs) == 0 &&
	    (long long)vfs.f_bavail * (long long)vfs.f_frsize <
	    size + full + full / 5 + 100000000)
		die("not enough room: this needs %lld MB free",
		    (size + full + full / 5) / 1000000 + 100);
	human(size, sz, sizeof(sz));
	msg("%lu packages, %s to download", (unsigned long)n, sz);

	for (i = 0; i < n; i++) {
		pathf(file, "%s/%s-%s.tar.zst", dir, e[i]->name, e[i]->ver);
		pathf(what, "download/%s/%s-%s.tar.zst", e[i]->rel, e[i]->name,
		      e[i]->ver);
		if (!exists(file) || !sum_ok(file, e[i]->sum)) {
			if (!fetch(what, file, 0))
				die("cannot download %s", what);
			/* What was left of another try may be wrong. */
			if (!sum_ok(file, e[i]->sum) &&
			    (!fetch(what, file, 1) || !sum_ok(file, e[i]->sum))) {
				unlink(file);
				die("%s: not what the index says: nothing done",
				    what);
			}
		}
		add_pkg(&in, e[i]->name, e[i]->ver, file, e[i]->sum, 0);
	}
	change(&in, NULL, release, keep);
	rmrf(dir);
}

static int is_local(const char *name)
{
	char p[PATH_MAX];

	return exists(pathf(p, "%s/%s/origin", db, name));
}

/* Compare versions: numbers by value, the rest letter by letter. */
static int compare_versions(const char *a, const char *b)
{
	while (*a && *b) {
		if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
			char *enda, *endb;
			unsigned long long x = strtoull(a, &enda, 10);
			unsigned long long y = strtoull(b, &endb, 10);

			if (x != y)
				return x < y ? -1 : 1;
			a = enda;
			b = endb;
		} else if (*a != *b) {
			return (unsigned char)*a < (unsigned char)*b ? -1 : 1;
		} else {
			a++;
			b++;
		}
	}
	return (*a != 0) - (*b != 0);
}

/*
 * A package built with -s is the user's until Kosmos publishes it anew:
 * in a release later than the one the system had when it was built, and
 * not in an older version. kpm 0.5 did not write down that release.
 */
static int is_taken_over(const struct entry *e, const char *ver)
{
	char p[PATH_MAX], line[128], rel[64];

	if (compare_versions(e->ver, ver) < 0)
		return 0;
	if (!read_word(pathf(p, "%s/%s/origin", db, e->name), line, sizeof(line)) ||
	    sscanf(line, "local %63s", rel) != 1)
		return 1;
	return compare_versions(e->rel, rel) > 0;
}

static void print_left_alone(const struct entry *e, const char *ver)
{
	int c = compare_versions(ver, e->ver);

	if (c > 0)
		msg("%s %s: built by you, newer than the one of Kosmos (%s)",
		    e->name, ver, e->ver);
	else if (c == 0)
		msg("%s %s: built by you", e->name, ver);
	else
		msg("%s %s: built by you; Kosmos has %s, to use it: "
		    "kpm install %s", e->name, ver, e->ver, e->name);
}

static int is_installed(const char *name)
{
	char v[256];

	return installed_version(name, v, sizeof(v));
}

static int empty_db(void)
{
	struct dirent *de;
	DIR *d = opendir(db);
	int n = 0;

	while (d && (de = readdir(d)))
		n += de->d_name[0] != '.';
	if (d)
		closedir(d);
	return n == 0;
}

/* Mark in want[] a package and what it lacks. */
static void want_entry(char *want, const char *name, int depth)
{
	struct entry *e = lookup(name);
	char *deps, *d, *save_ptr;

	if (depth > MAX_DEPTH)
		die("%s: dependency loop", name);
	if (!e)
		die("%s: not in Kosmos %s; to build it from its recipe: "
		    "kpm install -s %s", name, idx_ver, name);
	if (want[e - idx])
		return;
	want[e - idx] = 1;
	if (strcmp(e->deps, "-") == 0)
		return;
	deps = xstrdup(e->deps);
	for (d = strtok_r(deps, ",", &save_ptr); d;
	     d = strtok_r(NULL, ",", &save_ptr))
		if (!is_installed(d))
			want_entry(want, d, depth + 1);
	free(deps);
}

/* The wanted entries, in the order of the index: glibc comes early. */
static struct entry **wanted(const char *want, size_t *n)
{
	struct entry **l = xmalloc((nidx + 1) * sizeof(*l));
	size_t i;

	*n = 0;
	for (i = 0; i < nidx; i++)
		if (want[i])
			l[(*n)++] = &idx[i];
	return l;
}

/*
 * Compare with the index. A package counts as the same if it is the very
 * file of the index. For those built with -s, see is_taken_over().
 */
static struct entry **news(size_t *n, int print)
{
	char *want = xmalloc(nidx + 1), p[PATH_MAX], sum[128], ver[256], sz[32];
	struct entry **l;
	long long size = 0;
	size_t i;

	memset(want, 0, nidx + 1);
	for (i = 0; i < nidx; i++) {
		struct entry *e = &idx[i];

		if (!installed_version(e->name, ver, sizeof(ver)))
			continue;
		if (is_local(e->name)) {
			if (is_taken_over(e, ver))
				want_entry(want, e->name, 0);
			else if (print)
				print_left_alone(e, ver);
			continue;
		}
		if (!read_word(pathf(p, "%s/%s/sum", db, e->name), sum, sizeof(sum)) ||
		    strcmp(sum, e->sum) != 0)
			want_entry(want, e->name, 0);
	}
	l = wanted(want, n);
	free(want);
	for (i = 0; print && i < *n; i++) {
		if (!installed_version(l[i]->name, ver, sizeof(ver)))
			printf("%s %s (new)\n", l[i]->name, l[i]->ver);
		else if (strcmp(ver, l[i]->ver) == 0)
			printf("%s %s (%s)\n", l[i]->name, ver, is_local(l[i]->name) ?
			       "in place of yours" : "built again");
		else
			printf("%s %s -> %s\n", l[i]->name, ver, l[i]->ver);
		size += l[i]->size;
	}
	if (print) {
		human(size, sz, sizeof(sz));
		if (*n)
			msg("Kosmos %s: %lu packages, %s", idx_ver,
			    (unsigned long)*n, sz);
		else
			msg("Kosmos %s: up to date", idx_ver);
	}
	return l;
}

/* ---- Commands ------------------------------------------------------- */

static void install_source(const char *name, int depth, int force, int local);
static void install_index(const char *name);

/* Install one package or, for a dependency, make sure it is there. */
static void install_index(const char *name)
{
	char *want = xmalloc(nidx + 1), rel[64];
	struct entry **l;
	size_t n;

	memset(want, 0, nidx + 1);
	if (installed_release(rel, sizeof(rel)) ? strcmp(rel, idx_ver) != 0
						: !empty_db())
		die("this system is not at Kosmos %s yet: kpm update first", idx_ver);
	want_entry(want, name, 0);
	l = wanted(want, &n);
	change_from_index(l, n, idx_ver, 0);
	free(l);
	free(want);
}

/* What a list of the recipe in rdir asks for, if it is not there yet. */
static void install_needed(const char *rdir, const char *file, int depth,
			   int local)
{
	struct list l = names_in(rdir, file);
	size_t i;

	for (i = 0; i < l.n; i++) {
		if (!lookup(l.v[i]))
			install_source(l.v[i], depth + 1, 0, local);
		else if (!is_installed(l.v[i]))
			install_index(l.v[i]);
	}
	free_list(&l);
}

static void install_source(const char *name, int depth, int force, int local)
{
	char ver[256], old[256], p[PATH_MAX], file[PATH_MAX];
	struct pkgs in = { NULL, 0 };

	if (depth > MAX_DEPTH)
		die("%s: dependency loop", name);
	recipe_version(name, ver, sizeof(ver));
	if (!force && installed_version(name, old, sizeof(old)) &&
	    strcmp(old, ver) == 0)
		return;
	pathf(p, "%s/%s", repo, name);
	install_needed(p, "depends", depth, local);

	pkg_path(file, name, ver);
	if (!exists(file)) {
		install_needed(p, "makedepends", depth, local);
		build(name);
	}
	add_pkg(&in, name, ver, file, NULL, local);
	change(&in, NULL, NULL, 0);
}

/* ---- Capsules ---------------------------------------------------------- */

/*
 * The index of the capsules:
 *
 *   capsules <serial> <date>
 *   <name> <version> <sha256> <size> <MB needed>
 *
 * A capsule:
 *
 *   /opt/capsule/<name>/current  what is used: root/, capsule.conf, share/, and
 *                            version, sum and, if "kpm update" brought
 *                            it, the number of that update
 *                   old      the one before, the same
 *                   new      one being built
 *                   share    a link to current/share, for the menus
 *                   cache    downloads
 *                   data     what belongs to the user
 *
 * The launcher keeps a shared lock on the tree it runs from.
 */
struct capsule_entry {
	char *name, *ver, *sum;
	long long size, need;
};

static struct capsule_entry *cidx;
static size_t ncidx;

/* capsuledir/<name>, or a file in it. */
static char *capsule_path(char *buf, const char *name, const char *rest)
{
	return pathf(buf, "%s/%s%s%s", capsuledir, name, *rest ? "/" : "",
		     rest);
}

static int is_capsule(const char *name)
{
	char p[PATH_MAX];
	struct stat st;

	return *name != '.' && !strchr(name, '/') &&
	       lstat(capsule_path(p, name, ""), &st) == 0 &&
	       S_ISDIR(st.st_mode);
}

/* A folder an install left half way has no current/: not a capsule yet. */
static int is_made(const char *name)
{
	char p[PATH_MAX];

	return exists(capsule_path(p, name, "current"));
}

static struct list all_capsules(void)
{
	struct list l = { NULL, 0 };
	struct dirent **names;
	int i, n = scandir(capsuledir, &names, NULL, alphasort);

	for (i = 0; i < n; i++) {
		if (is_capsule(names[i]->d_name))
			add(&l, names[i]->d_name);
		free(names[i]);
	}
	if (n >= 0)
		free(names);
	return l;
}

/* A line of current/<what>, or "" . */
static const char *capsule_word(const char *name, const char *what, char *buf,
			    size_t size)
{
	char p[PATH_MAX], q[PATH_MAX];

	pathf(q, "current/%s", what);
	if (!read_word(capsule_path(p, name, q), buf, size))
		buf[0] = '\0';
	return buf;
}

static int in_use(const char *name, const char *tree)
{
	char p[PATH_MAX];
	int fd, busy;

	fd = open(capsule_path(p, name, tree),
		  O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	busy = flock(fd, LOCK_EX | LOCK_NB) < 0;
	close(fd);
	return busy;
}

static void rename_or_die(const char *from, const char *to)
{
	if (rename(from, to) < 0)
		die("%s: %s", to, strerror(errno));
}

static void swap_capsule(const char *name)
{
	char p[PATH_MAX], q[PATH_MAX];

	capsule_path(p, name, "current");
	capsule_path(q, name, "old");
	if (renameat2(AT_FDCWD, p, AT_FDCWD, q, RENAME_EXCHANGE) < 0)
		die("cannot swap %s: %s", p, strerror(errno));
}

/* The menus look for the entry of a capsule in <name>/share. */
static void link_share(const char *name)
{
	char p[PATH_MAX];
	struct stat st;

	if (lstat(capsule_path(p, name, "share"), &st) != 0 &&
	    symlink("current/share", p) < 0)
		die("%s: %s", p, strerror(errno));
}

/* Undo what update id changed in the capsules; returns how many. */
static int back_capsules(long id)
{
	struct list l = all_capsules();
	char p[PATH_MAX], ver[256];
	size_t i;
	int n = 0;

	for (i = 0; i < l.n; i++) {
		const char *name = l.v[i];

		capsule_path(p, name, "current/update");
		if (read_number(p) != id ||
		    !exists(capsule_path(p, name, "old")))
			continue;
		ignore_signals();
		/* What goes back in use was not brought by any update. */
		unlink(capsule_path(p, name, "old/update"));
		swap_capsule(name);
		sync_all_capsules();
		heed_signals();
		capsule_word(name, "version", ver, sizeof(ver));
		msg("%s: back to %s", name, *ver ? ver : "how it was");
		n++;
	}
	free_list(&l);
	return n;
}

static struct capsule_entry *lookup_capsule(const char *name)
{
	size_t i;

	for (i = 0; i < ncidx; i++)
		if (strcmp(cidx[i].name, name) == 0)
			return &cidx[i];
	return NULL;
}

static void read_capsules(const char *path, long *serial)
{
	struct list l = read_lines(path);
	size_t i;

	if (!l.n || sscanf(l.v[0], "capsules %ld", serial) != 1)
		die("%s: not an index of capsules", path);
	cidx = xmalloc(l.n * sizeof(*cidx));
	ncidx = 0;
	for (i = 1; i < l.n; i++) {
		struct capsule_entry *b = &cidx[ncidx++];
		char *w[6];
		int n = 0;

		for (w[n] = strtok(l.v[i], " "); w[n] && n < 5;)
			w[++n] = strtok(NULL, " ");
		if (n != 5 || w[5] || strlen(w[2]) != 64)
			die("%s: bad line %lu", path, (unsigned long)i + 1);
		check_word(w[0]);
		check_word(w[1]);
		b->name = w[0];
		b->ver = w[1];
		b->sum = w[2];
		b->size = atoll(w[3]);
		b->need = atoll(w[4]);
	}
}

/*
 * Get the index of the capsules. Returns 0 if there is no good one: then the
 * capsules are left as they are, and the system goes on all the same.
 */
static int get_capsules(int store)
{
	static int have;
	char dir[PATH_MAX], index[PATH_MAX], sig[PATH_MAX], key[PATH_MAX];
	char p[PATH_MAX], s[64];
	char tmp[] = "/tmp/kpm-XXXXXX";
	long serial = 0, seen;
	int ok = 0;

	if (have)
		return 1;
	if (store) {
		mkdirs(pathf(dir, "%s/net/capsules", cache));
	} else {
		if (!mkdtemp(tmp))
			die("%s: %s", tmp, strerror(errno));
		pathf(dir, "%s", tmp);
	}
	pathf(index, "%s/capsules", dir);
	pathf(sig, "%s/capsules.sig", dir);
	stored_key(key);
	if (!fetch("download/capsules/capsules", index, 1) ||
	    !fetch("download/capsules/capsules.sig", sig, 1)) {
		msg("capsules: cannot get their index from %s", url_base);
	} else if (!signed_main(dir, key, index, sig)) {
		msg("capsules: their index is not signed by the main key");
	} else {
		read_capsules(index, &serial);
		seen = read_number(pathf(p, "%s/capsule-serial", top));
		if (serial < seen) {
			msg("capsules: their index is older than one seen "
			    "before (%ld, had %ld)", serial, seen);
			ncidx = 0;
		} else {
			ok = 1;
		}
	}
	if (ok && store) {
		snprintf(s, sizeof(s), "%ld\n", serial);
		write_safe(pathf(p, "%s/capsule-serial", top), s);
	}
	rmrf(dir);
	have = ok;
	return ok;
}

/* Is there a capsule package to run and build capsules with? */
static int have_launcher(void)
{
	if (is_installed("capsule"))
		return 1;
	if (!lookup("capsule")) {
		msg("capsules: this Kosmos has no capsule package yet: "
		    "kpm update first");
		return 0;
	}
	install_index("capsule");
	return 1;
}

/*
 * Build the version of the index beside the one in use and swap them.
 * updating: "kpm back" will undo it. Returns 0 if the capsule stays as it was.
 */
static int place_capsule(const struct capsule_entry *b, int updating)
{
	char dir[PATH_MAX], def[PATH_MAX], file[PATH_MAX], what[PATH_MAX];
	char new[PATH_MAX], p[PATH_MAX], q[PATH_MAX], num[96];
	char mkcapsule[PATH_MAX], launcher[PATH_MAX];
	struct statvfs vfs;

	if (in_use(b->name, "old")) {
		msg("%s: the version before is still running: close it and "
		    "try again", b->name);
		return 0;
	}
	mkdirs(capsule_path(p, b->name, ""));
	if (statvfs(p, &vfs) == 0 &&
	    (long long)vfs.f_bavail * (long long)vfs.f_frsize <
	    b->need * 1000000) {
		msg("%s: not enough room: it needs %lld MB free", b->name,
		    b->need);
		return 0;
	}

	mkdirs(pathf(dir, "%s/net/capsules", cache));
	pathf(file, "%s/%s-%s.tar.zst", dir, b->name, b->ver);
	pathf(what, "download/capsules/%s-%s.tar.zst", b->name, b->ver);
	if ((!exists(file) || !sum_ok(file, b->sum)) &&
	    (!fetch(what, file, 1) || !sum_ok(file, b->sum))) {
		unlink(file);
		msg("%s: cannot get %s as the index says it is", b->name, what);
		return 0;
	}
	pathf(def, "%s/def/%s", dir, b->name);
	rmrf(def);
	mkdirs(def);
	{
		char *argv[] = { "tar", "-I", "zstd -q", "-xf", file, "-C", def,
			NULL };

		if (!run(NULL, NULL, argv))
			die("%s: cannot unpack %s", b->name, file);
	}

	msg("%s %s: making the capsule", b->name, b->ver);
	capsule_path(new, b->name, "new");
	rmrf(new);
	{
		char *argv[] = { "sh", mkcapsule, def, new, NULL };

		pathf(mkcapsule, "%s/usr/lib/capsule/mkcapsule.sh", root);
		if (!run(NULL, NULL, argv)) {
			rmrf(new);
			msg("%s: it could not be made", b->name);
			return 0;
		}
	}
	{
		/* The launcher has to understand the new capsule.conf. */
		char *argv[] = { launcher, "--check", p, NULL };

		pathf(launcher, "%s/usr/bin/capsule", root);
		pathf(p, "%s/capsule.conf", new);
		if (!run(NULL, NULL, argv)) {
			rmrf(new);
			msg("%s: it needs a newer capsule package: "
			    "kpm update first", b->name);
			return 0;
		}
	}
	snprintf(num, sizeof(num), "%s\n", b->ver);
	write_file(pathf(p, "%s/version", new), num);
	snprintf(num, sizeof(num), "%s\n", b->sum);
	write_file(pathf(p, "%s/sum", new), num);
	if (updating) {
		snprintf(num, sizeof(num), "%ld\n", this_update());
		write_file(pathf(p, "%s/update", new), num);
	}
	sync_all_capsules();

	ignore_signals();
	capsule_path(p, b->name, "current");
	if (exists(p)) {
		capsule_path(q, b->name, "old");
		rmrf(q);
		step();
		rename_or_die(new, q);
		step();
		swap_capsule(b->name);
	} else {
		/* An old/ with no current/ is a leftover, not a version. */
		rmrf(capsule_path(q, b->name, "old"));
		step();
		rename_or_die(new, p);
	}
	step();
	link_share(b->name);
	sync_all_capsules();
	heed_signals();
	rmrf(dir);
	msg("%s %s: installed (capsule)", b->name, b->ver);
	return 1;
}

/* Is the capsule not the one of the index? */
static int capsule_stale(const struct capsule_entry *b)
{
	char sum[128];

	capsule_word(b->name, "sum", sum, sizeof(sum));
	return strcmp(sum, b->sum) != 0;
}

/* Say what there is to do in the capsules, and do it if asked. */
static void update_capsules(int doit, int store)
{
	struct list l = all_capsules();
	char ver[256];
	int launcher = 0;
	size_t i;

	if (!l.n)
		return;
	if (!get_capsules(store)) {
		msg("capsules: left as they are");
		failed = 1;
		return;
	}
	for (i = 0; i < l.n; i++) {
		struct capsule_entry *b = lookup_capsule(l.v[i]);

		if (!b || !is_made(b->name))
			continue;
		if (doit)
			link_share(b->name);
		if (!capsule_stale(b))
			continue;
		capsule_word(b->name, "version", ver, sizeof(ver));
		printf("%s %s -> %s (capsule)\n", b->name,
		       *ver ? ver : "?", b->ver);
		if (!doit)
			continue;
		if (!launcher && !have_launcher()) {
			failed = 1;
			break;
		}
		launcher = 1;
		if (!place_capsule(b, 1))
			failed = 1;
	}
	free_list(&l);
}

/* Install name if it is a capsule; returns 0 if it is not one. */
static int install_capsule(const char *name)
{
	struct capsule_entry *b;
	char p[PATH_MAX];

	check_name(name);
	if (!get_capsules(1))
		die("%s is not a package, and the capsules cannot be reached",
		    name);
	b = lookup_capsule(name);
	if (!b)
		return 0;
	if (exists(capsule_path(p, name, "current")) && !capsule_stale(b)) {
		link_share(name);
		msg("%s %s is installed already", name, b->ver);
		return 1;
	}
	/* A second one beside it would look like the user's data is gone. */
	if (!exists(capsule_path(p, name, "current")) &&
	    exists(pathf(p, "%s/opt/box/%s", root, name))) {
		msg("%s: there is a box in /opt/box/%s: move it first "
		    "(convert-box.sh)", name, name);
		failed = 1;
		return 1;
	}
	if (!have_launcher() || !place_capsule(b, 0))
		failed = 1;
	return 1;
}

static void print_capsule(const char *name)
{
	char ver[256];

	capsule_word(name, "version", ver, sizeof(ver));
	printf("%s %s (capsule)\n", name, *ver ? ver : "?");
}

static void remove_pkgs(char **names, int n)
{
	struct list out = { NULL, 0 }, gone = { NULL, 0 };
	char p[PATH_MAX];
	struct dirent *de;
	size_t i;
	DIR *d;

	/* Look at everything before removing anything. */
	for (i = 0; i < (size_t)n; i++) {
		check_name(names[i]);
		if (is_installed(names[i])) {
			if (!in_list(&out, names[i]))
				add(&out, names[i]);
		} else if (!is_capsule(names[i])) {
			die("%s: not installed", names[i]);
		} else if (in_use(names[i], "current") ||
			   in_use(names[i], "old")) {
			die("%s: it is running: close it first", names[i]);
		} else if (!in_list(&gone, names[i])) {
			add(&gone, names[i]);
		}
	}
	if (in_list(&out, "capsule")) {
		struct list l = all_capsules();

		for (i = 0; i < l.n; i++)
			if (is_made(l.v[i]) && !in_list(&gone, l.v[i]))
				die("capsule: needed by %s", l.v[i]);
		free_list(&l);
	}
	d = opendir(db);
	while (d && (de = readdir(d))) {
		struct list deps;

		if (de->d_name[0] == '.' || in_list(&out, de->d_name))
			continue;
		deps = depends_of(pathf(p, "%s/%s", db, de->d_name));
		for (i = 0; i < out.n; i++)
			if (in_list(&deps, out.v[i]))
				die("%s: needed by %s", out.v[i], de->d_name);
		free_list(&deps);
	}
	if (d)
		closedir(d);
	for (i = 0; i < gone.n; i++) {
		rmrf(capsule_path(p, gone.v[i], ""));
		msg("%s: removed, with its data", gone.v[i]);
	}
	if (out.n)
		change(NULL, &out, NULL, 0);
}

static void print_pkg(const char *name)
{
	char ver[256] = "?";

	installed_version(name, ver, sizeof(ver));
	printf("%s %s%s\n", name, ver, is_local(name) ? " (built by you)" : "");
}

static void update_source(const char *name)
{
	char ver[256], old[256], p[PATH_MAX];

	if (!exists(pathf(p, "%s/%s/version", repo, name)))
		return; /* no recipe: leave it alone */
	recipe_version(name, ver, sizeof(ver));
	installed_version(name, old, sizeof(old));
	if (strcmp(ver, old) != 0) {
		msg("%s: %s -> %s", name, old, ver);
		install_source(name, 0, 0, is_local(name));
	}
}

static void update(void)
{
	struct entry **l;
	char rel[64];
	size_t n;

	get_index(1);
	l = news(&n, 1);
	if (n)
		change_from_index(l, n, idx_ver, 1);
	else if (!installed_release(rel, sizeof(rel)) || strcmp(rel, idx_ver) != 0)
		change(NULL, NULL, idx_ver, 0);
	free(l);
	/* After the system: a capsule may need the newer launcher. */
	update_capsules(1, 1);
}

/* One kpm at a time. The lock goes when the program ends. */
static void lock(void)
{
	char p[PATH_MAX];
	struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
	int fd = open(pathf(p, "%s/lock", top), O_RDWR | O_CREAT | O_CLOEXEC, 0644);

	if (fd < 0)
		die("%s: %s", p, strerror(errno));
	if (fcntl(fd, F_SETLK, &fl) < 0)
		die("another kpm is at work");
}

static void usage(void)
{
	fputs("usage: kpm check|update|back|resume|list\n"
	      "       kpm install [-s] pkg...\n"
	      "       kpm remove|build pkg...\n"
	      "       kpm update -s\n", stderr);
	exit(1);
}

static const char *setting(const char *name, const char *def)
{
	const char *v = getenv(name);

	return v && *v ? v : def;
}

int main(int argc, char *argv[])
{
	const char *cmd;
	char p[PATH_MAX];
	int i, src;
	size_t n;

	if (argc < 2)
		usage();
	cmd = argv[1];
	src = argc > 2 && strcmp(argv[2], "-s") == 0;

	repo = setting("KPM_REPO", "/var/db/kosmos/repo");
	cache = setting("KPM_CACHE", "/var/cache/kosmos");
	url_base = setting("KPM_URL", URL);
	keys = setting("KPM_KEYS", KEYS);
	root = setting("KPM_ROOT", "/");
	pathf(p, "%s", root);
	for (n = strlen(p); n > 0 && p[n - 1] == '/';)
		p[--n] = '\0';
	root = xstrdup(p); /* "" is the system itself */
	pathf(top, "%s/var/db/kosmos", root);
	pathf(db, "%s/installed", top);
	pathf(txn, "%s/txn", top);
	pathf(capsuledir, "%s/opt/capsule", root);
	umask(022);

	if (strcmp(cmd, "list") == 0) {
		struct list l = all_capsules();

		each_installed(print_pkg);
		for (n = 0; n < l.n; n++)
			if (is_made(l.v[n]))
				print_capsule(l.v[n]);
		return 0;
	}
	if (strcmp(cmd, "build") == 0) {
		if (argc < 3)
			usage();
		for (i = 2; i < argc; i++)
			build(argv[i]);
		return 0;
	}
	if (strcmp(cmd, "check") == 0) {
		int store = geteuid() == 0 || *root;

		if (store) {
			mkdirs(db);
			lock();
		}
		get_index(store);
		free(news(&n, 1));
		update_capsules(0, store);
		return 0;
	}

	if (geteuid() != 0 && !*root)
		die("%s: must be root", cmd);
	mkdirs(db);
	lock();
	if (strcmp(cmd, "back") == 0) {
		go_back();
		return 0;
	}
	resume();
	if (strcmp(cmd, "resume") == 0)
		return failed;

	if (strcmp(cmd, "update") == 0) {
		if (src)
			each_installed(update_source);
		else
			update();
		return failed;
	}
	if (argc < 3 + src)
		usage();
	if (strcmp(cmd, "remove") == 0) {
		remove_pkgs(argv + 2, argc - 2);
		return failed;
	}
	if (strcmp(cmd, "install") != 0)
		usage();
	/* With no release known yet, all there is are the recipes. */
	read_index(pathf(p, "%s/index", top));
	for (i = 2 + src; i < argc; i++) {
		if (src || !nidx)
			install_source(argv[i], 0, 1, src);
		else if (lookup(argv[i]) || !install_capsule(argv[i]))
			install_index(argv[i]);
	}
	return failed;
}
