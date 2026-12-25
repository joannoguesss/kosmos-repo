/*
 * kpm - the Kosmos package manager.
 *
 * A recipe is a directory in the repo ($KPM_REPO, /var/db/kosmos/repo):
 *
 *   version   one line, e.g. "2.23"
 *   source    one "url md5" pair per line, or a path relative to the
 *             recipe for files kept in it; archives are unpacked into
 *             the build directory (top directory stripped), any other
 *             file (a patch, say) is copied there; a third word "keep"
 *             copies an archive too, for the build script to unpack
 *   depends   optional, one package name per line
 *   build     sh script run inside the build directory, $1 = DESTDIR
 *   post-install
 *             optional sh script run in / after installing to /
 *
 * Files under /etc that already exist are kept; a differing packaged
 * copy is saved as <file>.new.
 *
 * Built packages are plain tarballs in $KPM_CACHE/pkg. The database of
 * installed packages is $KPM_ROOT/var/db/kosmos/installed/<name>/, with
 * the files "version", "files" and "depends".
 *
 * Only libc. Downloads are done by ncp, md5 sums by md5sum, packing by
 * tar and building by sh.
 */

#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef NCP
#define NCP "ncp"
#endif

#define MAX_DEPTH 32

struct list {
	char **v;
	size_t n;
};

static const char *repo, *root, *cache;
static char db[PATH_MAX];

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
 * Run argv in dir (NULL: here). If out is set, stdout goes to that file.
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

/* Read a file into a list of lines, without '\n'. Missing file: empty. */
static struct list read_lines(const char *path)
{
	struct list l = { NULL, 0 };
	size_t cap = 0;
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
		if (l.n == cap) {
			cap = cap ? cap * 2 : 64;
			l.v = realloc(l.v, cap * sizeof(*l.v));
			if (!l.v)
				die("out of memory");
		}
		l.v[l.n++] = xstrdup(line);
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

static void write_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	if (!f || fputs(text, f) < 0 || fclose(f) != 0)
		die("cannot write %s", path);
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

static struct list depends_of(const char *dir)
{
	char p[PATH_MAX];
	struct list l = read_lines(pathf(p, "%s/depends", dir));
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

static int md5_ok(const char *file, const char *md5)
{
	char tmp[PATH_MAX], sum[64] = "";
	char *argv[] = { "md5sum", (char *)file, NULL };
	int ok;

	pathf(tmp, "%s.md5", file);
	ok = run(NULL, tmp, argv) && read_word(tmp, sum, sizeof(sum));
	unlink(tmp);
	if (!ok)
		return 0;
	sum[32] = '\0';
	return strcmp(sum, md5) == 0;
}

/*
 * Get one source and put it in src/: a file kept in the recipe, or a
 * download (skipped if already cached with the right md5).
 */
static void get_source(const char *name, const char *rdir, char *line,
		       const char *src)
{
	char dir[PATH_MAX], file[PATH_MAX], *url, *md5, *opt, *base;

	url = strtok(line, " \t");
	md5 = strtok(NULL, " \t");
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

		if (!md5 || strlen(md5) != 32)
			die("%s: bad source line (want: url md5)", name);
		mkdirs(pathf(dir, "%s/src/%s", cache, name));
		pathf(file, "%s/%s", dir, base);
		if (!exists(file) || !md5_ok(file, md5)) {
			msg("%s: downloading %s", name, base);
			if (!run(NULL, NULL, argv))
				die("%s: download failed: %s", name, url);
			if (!md5_ok(file, md5)) {
				unlink(file);
				die("%s: md5 mismatch for %s", name, base);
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

static void pkg_path(char *buf, const char *name, const char *ver)
{
	pathf(buf, "%s/pkg/%s-%s.tar", cache, name, ver);
}

static void build(const char *name)
{
	char ver[256], rdir[PATH_MAX], work[PATH_MAX], src[PATH_MAX];
	char dest[PATH_MAX], script[PATH_MAX], pkg[PATH_MAX], p[PATH_MAX];
	struct list sources;
	size_t i;

	recipe_version(name, ver, sizeof(ver));
	pathf(rdir, "%s/%s", repo, name);
	pathf(script, "%s/build", rdir);
	if (!exists(script))
		die("%s: recipe has no build script", name);

	msg("%s %s: building", name, ver);
	pathf(work, "/tmp/kpm-%s", name);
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

	mkdirs(pathf(p, "%s/pkg", cache));
	pkg_path(pkg, name, ver);
	{
		char *argv[] = { "tar", "--owner=0", "--group=0",
			"--numeric-owner", "-cf", pkg, "-C", dest, ".", NULL };

		if (!run(NULL, NULL, argv))
			die("%s: cannot pack %s", name, pkg);
	}
	rmrf(work);
	msg("%s %s: built %s", name, ver, pkg);
}

/* Is entry listed by an installed package other than self? */
static int owned_by_other(const char *entry, const char *self)
{
	DIR *d = opendir(db);
	struct dirent *de;
	char p[PATH_MAX];
	int found = 0;

	if (!d)
		return 0;
	while (!found && (de = readdir(d))) {
		struct list l;

		if (de->d_name[0] == '.' || strcmp(de->d_name, self) == 0)
			continue;
		l = read_lines(pathf(p, "%s/%s/files", db, de->d_name));
		found = in_list(&l, entry);
		free_list(&l);
	}
	closedir(d);
	return found;
}

/*
 * Delete the files of a list, last first, so that directories come
 * after their contents. Entries also in keep, or owned by another
 * package, stay. Directories are only removed when empty.
 */
static void remove_files(const struct list *files, const struct list *keep,
			 const char *self)
{
	char p[PATH_MAX];
	size_t i, len;
	struct stat st;

	for (i = files->n; i-- > 0;) {
		const char *e = files->v[i];

		if (e[0] == '.' && e[1] == '/')
			e += 2;
		len = strlen(e);
		if (len == 0 || strcmp(e, ".") == 0)
			continue;
		if (keep && in_list(keep, files->v[i]))
			continue;
		pathf(p, "%s/%s", root, e);
		if (e[len - 1] == '/') {
			p[strlen(p) - 1] = '\0';
			rmdir(p); /* fails if not empty: fine */
			continue;
		}
		if (owned_by_other(files->v[i], self))
			continue;
		if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode))
			rmdir(p);
		else if (unlink(p) < 0 && errno != ENOENT)
			fprintf(stderr, "kpm: %s: %s\n", p, strerror(errno));
	}
}

/* 1 if both files have the same bytes. */
static int same_file(const char *a, const char *b)
{
	FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
	int ca, cb, same = fa && fb;

	while (same) {
		ca = getc(fa);
		cb = getc(fb);
		if (ca != cb)
			same = 0;
		else if (ca == EOF)
			break;
	}
	if (fa)
		fclose(fa);
	if (fb)
		fclose(fb);
	return same;
}

/*
 * Unpack pkg into root. Files under /etc that already exist are never
 * overwritten: if the packaged copy differs it is put next to the old
 * one as <file>.new.
 */
static void extract(const char *name, const char *pkg, const char *idir,
		    const char *list)
{
	char keep[PATH_MAX], stage[PATH_MAX], p[PATH_MAX], q[PATH_MAX];
	const char *dir = *root ? root : "/";
	struct list files = read_lines(list), kept = { NULL, 0 };
	struct stat st;
	size_t i;
	FILE *f;

	pathf(keep, "%s/keep.tmp", idir);
	f = fopen(keep, "w");
	if (!f)
		die("cannot write %s", keep);
	for (i = 0; i < files.n; i++) {
		const char *e = files.v[i];
		size_t n = strlen(e);

		if (strncmp(e, "./etc/", 6) != 0 || e[n - 1] == '/')
			continue;
		pathf(p, "%s/%s", root, e + 2);
		if (lstat(p, &st) == 0 && S_ISREG(st.st_mode)) {
			fprintf(f, "%s\n", e);
			kept.n++;
		}
	}
	if (fclose(f) != 0)
		die("cannot write %s", keep);

	{
		char *argv[] = { "tar", "-xpf", (char *)pkg, "-C", (char *)dir,
			"--no-overwrite-dir", "--keep-directory-symlink",
			"--no-wildcards", "-X", keep, NULL };

		if (!run(NULL, NULL, argv))
			die("%s: cannot extract %s", name, pkg);
	}

	if (kept.n) {
		pathf(stage, "/tmp/kpm-stage-%s", name);
		rmrf(stage);
		mkdirs(stage);
		{
			char *argv[] = { "tar", "-xpf", (char *)pkg, "-C", stage,
				"--no-wildcards", "-T", keep, NULL };

			if (!run(NULL, NULL, argv))
				die("%s: cannot extract %s", name, pkg);
		}
		kept = read_lines(keep);
		for (i = 0; i < kept.n; i++) {
			const char *e = kept.v[i] + 2;

			pathf(p, "%s/%s", stage, e);
			pathf(q, "%s/%s", root, e);
			if (same_file(p, q))
				continue;
			pathf(q, "%s/%s.new", root, e);
			{
				char *argv[] = { "cp", "-p", p, q, NULL };

				if (!run(NULL, NULL, argv))
					die("%s: cannot write %s", name, q);
			}
			msg("%s: kept /%s, new version in /%s.new", name, e, e);
		}
		free_list(&kept);
		rmrf(stage);
	}
	free_list(&files);
	unlink(keep);
}

static void install(const char *name, int depth, int force)
{
	char ver[256], old[256], rdir[PATH_MAX], idir[PATH_MAX];
	char pkg[PATH_MAX], p[PATH_MAX], tmp[PATH_MAX];
	struct list deps, oldfiles, newfiles;
	size_t i;
	int upgrade;

	if (depth > MAX_DEPTH)
		die("%s: dependency loop", name);
	recipe_version(name, ver, sizeof(ver));
	upgrade = installed_version(name, old, sizeof(old));
	if (upgrade && !force && strcmp(old, ver) == 0)
		return;

	pathf(rdir, "%s/%s", repo, name);
	deps = depends_of(rdir);
	for (i = 0; i < deps.n; i++)
		install(deps.v[i], depth + 1, 0);
	free_list(&deps);

	pkg_path(pkg, name, ver);
	if (!exists(pkg))
		build(name);

	msg("%s %s: installing", name, ver);
	pathf(idir, "%s/%s", db, name);
	mkdirs(idir);
	pathf(tmp, "%s/files.new", idir);
	{
		char *argv[] = { "tar", "-tf", pkg, NULL };

		if (!run(NULL, tmp, argv))
			die("%s: cannot read %s", name, pkg);
	}
	extract(name, pkg, idir, tmp);

	/* On upgrade, drop the files the new version no longer has. */
	oldfiles = read_lines(pathf(p, "%s/files", idir));
	newfiles = read_lines(tmp);
	remove_files(&oldfiles, &newfiles, name);
	free_list(&oldfiles);
	free_list(&newfiles);

	if (rename(tmp, pathf(p, "%s/files", idir)) < 0)
		die("%s: %s", p, strerror(errno));
	snprintf(tmp, sizeof(tmp), "%s\n", ver);
	write_file(pathf(p, "%s/version", idir), tmp);
	unlink(pathf(p, "%s/depends", idir));
	pathf(tmp, "%s/depends", rdir);
	if (exists(tmp)) {
		char *argv[] = { "cp", tmp, p, NULL };

		run(NULL, NULL, argv);
	}
	pathf(p, "%s/post-install", rdir);
	if (exists(p)) {
		char *argv[] = { "sh", "-e", p, NULL };

		if (*root)
			msg("%s: not running post-install (KPM_ROOT is set)", name);
		else if (!run("/", NULL, argv))
			die("%s: post-install failed", name);
	}
	msg("%s %s: installed", name, ver);
}

static void remove_pkg(const char *name)
{
	char ver[256], idir[PATH_MAX], p[PATH_MAX];
	struct list files;
	DIR *d;
	struct dirent *de;

	check_name(name);
	if (!installed_version(name, ver, sizeof(ver)))
		die("%s: not installed", name);

	d = opendir(db);
	while (d && (de = readdir(d))) {
		struct list deps;
		int needed;

		if (de->d_name[0] == '.' || strcmp(de->d_name, name) == 0)
			continue;
		deps = depends_of(pathf(p, "%s/%s", db, de->d_name));
		needed = in_list(&deps, name);
		free_list(&deps);
		if (needed)
			die("%s: needed by %s", name, de->d_name);
	}
	if (d)
		closedir(d);

	msg("%s %s: removing", name, ver);
	pathf(idir, "%s/%s", db, name);
	files = read_lines(pathf(p, "%s/files", idir));
	remove_files(&files, NULL, name);
	free_list(&files);
	rmrf(idir);
	msg("%s: removed", name);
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

static void print_pkg(const char *name)
{
	char ver[256] = "?";

	installed_version(name, ver, sizeof(ver));
	printf("%s %s\n", name, ver);
}

static void update_pkg(const char *name)
{
	char ver[256], old[256], p[PATH_MAX];

	if (!exists(pathf(p, "%s/%s/version", repo, name)))
		return; /* no recipe: leave it alone */
	recipe_version(name, ver, sizeof(ver));
	installed_version(name, old, sizeof(old));
	if (strcmp(ver, old) != 0) {
		msg("%s: %s -> %s", name, old, ver);
		install(name, 0, 0);
	}
}

static void usage(void)
{
	fputs("usage: kpm build|install|remove pkg...\n"
	      "       kpm list|update\n", stderr);
	exit(1);
}

int main(int argc, char *argv[])
{
	const char *cmd;
	int i;

	if (argc < 2)
		usage();
	cmd = argv[1];

	repo = getenv("KPM_REPO");
	if (!repo || !*repo)
		repo = "/var/db/kosmos/repo";
	cache = getenv("KPM_CACHE");
	if (!cache || !*cache)
		cache = "/var/cache/kosmos";
	root = getenv("KPM_ROOT");
	if (!root || !*root)
		root = "/";
	pathf(db, "%s%svar/db/kosmos/installed", root,
	      root[strlen(root) - 1] == '/' ? "" : "/");
	if (strcmp(root, "/") == 0)
		root = "";

	if (strcmp(cmd, "list") == 0) {
		each_installed(print_pkg);
		return 0;
	}

	if (strcmp(cmd, "build") != 0 && geteuid() != 0 && !*root)
		die("%s: must be root", cmd);
	mkdirs(db);
	umask(022);

	if (strcmp(cmd, "update") == 0) {
		each_installed(update_pkg);
		return 0;
	}
	if (argc < 3)
		usage();
	for (i = 2; i < argc; i++) {
		if (strcmp(cmd, "build") == 0)
			build(argv[i]);
		else if (strcmp(cmd, "install") == 0)
			install(argv[i], 0, 1);
		else if (strcmp(cmd, "remove") == 0)
			remove_pkg(argv[i]);
		else
			usage();
	}
	return 0;
}
