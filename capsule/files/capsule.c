/*
 * capsule - run a program sealed in its own capsule, /opt/capsule/<name>/.
 *
 * Installed setuid root. It builds a private view of the system (mount,
 * PID, IPC and UTS namespaces) whose root is the capsule, then drops to the
 * user who ran it. It needs no user namespaces.
 *
 *   capsule                 list the capsules
 *   capsule <name> [args]   run one
 *   capsule --check <file>  is this a capsule.conf this launcher knows?
 *
 * A capsule only sees: its own read-only tree, its own home (kept in
 * <capsule>/data/<uid>), and what capsule.conf asks for.
 *
 * The tree and capsule.conf are in <capsule>/current. A shared lock on that
 * folder while the program runs tells kpm not to delete it.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define CAPSULES "/opt/capsule"
#define NEW "/tmp/capsule"		/* the new root, in our private /tmp */
#define MAXENV 64

static uid_t uid;
static gid_t gid;

struct conf {
	char run[PATH_MAX];
	char share[NAME_MAX + 1];
	char *env[MAXENV];
	char *quiet;
	int nenv, wayland, audio, gpu;
};

static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("capsule: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	if (errno)
		fprintf(stderr, ": %s", strerror(errno));
	fputc('\n', stderr);
	exit(1);
}

#define fail(...) (errno = 0, die(__VA_ARGS__))

static const char *path(const char *fmt, ...)
{
	static char ring[8][PATH_MAX];
	static int i;
	va_list ap;
	char *p = ring[i = (i + 1) % 8];

	va_start(ap, fmt);
	if (vsnprintf(p, PATH_MAX, fmt, ap) >= PATH_MAX)
		fail("path too long");
	va_end(ap);
	return p;
}

/* Act with the file permissions of the user, or of root again. */
static void as_user(void)
{
	if (setegid(gid) || seteuid(uid))
		die("cannot switch to the user");
}

static void as_root(void)
{
	if (seteuid(0) || setegid(0))
		die("cannot switch back to root");
}

/* Only root may be able to change what a capsule is made of. */
static void check_owned_by_root(const char *p, const char *shown, mode_t type)
{
	struct stat st;

	if (lstat(p, &st))
		die("%s", shown);
	if ((st.st_mode & S_IFMT) != type || st.st_uid != 0 ||
	    (st.st_mode & 022))
		fail("%s must belong to root and only root may write it", shown);
}

static int good_name(const char *s)
{
	size_t i, n = strlen(s);

	if (n < 1 || n > 32 || !isalnum((unsigned char)s[0]))
		return 0;
	for (i = 0; i < n; i++)
		if (!islower((unsigned char)s[i]) &&
		    !isdigit((unsigned char)s[i]) && !strchr("-_.", s[i]))
			return 0;
	return 1;
}

/* shown: the name of file in messages, as it may be reached through /proc. */
static void read_conf(const char *file, const char *shown, struct conf *c)
{
	char line[PATH_MAX];
	FILE *f = fopen(file, "re");

	if (!f)
		die("%s", shown);
	while (fgets(line, sizeof line, f)) {
		char *v;

		line[strcspn(line, "\n")] = 0;
		if (!line[0] || line[0] == '#')
			continue;
		if (!(v = strchr(line, '=')))
			fail("%s: bad line: %s", shown, line);
		*v++ = 0;
		if (!strcmp(line, "run"))
			snprintf(c->run, sizeof c->run, "%s", v);
		else if (!strcmp(line, "env") && c->nenv < MAXENV)
			c->env[c->nenv++] = strdup(v);
		else if (!strcmp(line, "share") && !strchr(v, '/') &&
			 v[0] != '.')
			snprintf(c->share, sizeof c->share, "%s", v);
		else if (!strcmp(line, "wayland"))
			c->wayland = !strcmp(v, "yes");
		else if (!strcmp(line, "audio"))
			c->audio = !strcmp(v, "yes");
		else if (!strcmp(line, "gpu"))
			c->gpu = !strcmp(v, "yes");
		else if (!strcmp(line, "quiet"))
			c->quiet = strdup(v);
		else
			fail("%s: unknown or bad setting: %s", shown, line);
	}
	fclose(f);
	if (c->run[0] != '/')
		fail("%s: run= must be a full path", shown);
}

/* --- mounts ------------------------------------------------------------ */

static void mnt(const char *src, const char *dst, const char *type,
		unsigned long flags, const char *data)
{
	if (mount(src, dst, type, flags, data))
		die("mount %s", dst);
}

static void bindm(const char *src, const char *dst, unsigned long flags)
{
	mnt(src, dst, NULL, MS_BIND | MS_REC, NULL);
	if (flags)
		mnt(NULL, dst, NULL, MS_BIND | MS_REMOUNT | flags, NULL);
}

static void dir(const char *p, mode_t mode, uid_t u, gid_t g)
{
	if (mkdir(p, mode) && errno != EEXIST)
		die("mkdir %s", p);
	if (chown(p, u, g) || chmod(p, mode))
		die("%s", p);
}

static void empty_file(const char *p)
{
	int fd = open(p, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);

	if (fd < 0)
		die("%s", p);
	close(fd);
}

/*
 * Open, as the user and without following links, something of the user's
 * that is going to be mounted. Mounting through the descriptor means the
 * user cannot swap it for something else in between.
 */
static int user_fd(const char *p, mode_t type)
{
	struct stat st;
	int fd;

	as_user();
	fd = open(p, O_PATH | O_NOFOLLOW | O_CLOEXEC);
	as_root();
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) || (st.st_mode & S_IFMT) != type ||
	    st.st_uid != uid)
		fail("%s is not what it should be", p);
	return fd;
}

static const char *fd_path(int fd)
{
	return path("/proc/self/fd/%d", fd);
}

/* --- Wayland security context ------------------------------------------ */

/*
 * The capsule gets its own Wayland socket, marked as sandboxed, so that the
 * compositor hides from it screen capture, the clipboard of others,
 * virtual keyboards and the like. A few messages of the wire protocol
 * are enough, so no library is linked into this setuid program.
 */
struct msg {
	uint32_t w[64];
	int n;
};

static void put(struct msg *m, uint32_t v)
{
	m->w[m->n++] = v;
}

static void put_string(struct msg *m, const char *s)
{
	uint32_t len = strlen(s) + 1;

	put(m, len);
	memset(&m->w[m->n], 0, (len + 3) & ~3u);
	memcpy(&m->w[m->n], s, len);
	m->n += (len + 3) / 4;
}

static void send_msg(int s, uint32_t id, int op, struct msg *m,
		     const int *fds, int nfds)
{
	uint32_t head[2] = { id, (uint32_t)(8 + m->n * 4) << 16 | op };
	struct iovec iov[2] = { { head, 8 }, { m->w, (size_t)m->n * 4 } };
	union {
		struct cmsghdr h;
		char b[CMSG_SPACE(2 * sizeof(int))];
	} ctl;
	struct msghdr mh = { .msg_iov = iov, .msg_iovlen = 2 };

	if (nfds) {
		struct cmsghdr *c;

		mh.msg_control = ctl.b;
		mh.msg_controllen = CMSG_SPACE(nfds * sizeof(int));
		c = CMSG_FIRSTHDR(&mh);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN(nfds * sizeof(int));
		memcpy(CMSG_DATA(c), fds, nfds * sizeof(int));
	}
	if (sendmsg(s, &mh, MSG_NOSIGNAL) != 8 + m->n * 4)
		die("talking to the compositor");
	m->n = 0;
}

static void read_all(int s, void *p, size_t n)
{
	while (n) {
		ssize_t r = read(s, p, n);

		if (r <= 0)
			fail("the compositor closed the connection");
		p = (char *)p + r;
		n -= r;
	}
}

/* Read events until the sync callback; return the global name of iface. */
static uint32_t roundtrip(int s, uint32_t callback, const char *iface)
{
	static uint32_t body[1024];
	uint32_t head[2], found = 0;

	for (;;) {
		uint32_t size;

		read_all(s, head, 8);
		size = (head[1] >> 16) - 8;
		if (size > sizeof body)
			fail("message from the compositor too long");
		read_all(s, body, size);
		if (head[0] == 1 && (head[1] & 0xffff) == 0)
			fail("the compositor refused the security context");
		if (head[0] == callback)
			return found;
		/* wl_registry.global: name, interface, version */
		if (head[0] == 2 && (head[1] & 0xffff) == 0 && iface &&
		    !strncmp((char *)&body[2], iface, size - 8))
			found = body[0];
	}
}

static void security_context(const char *host, int listen_fd, int close_fd,
			     const char *app)
{
	static const char iface[] = "wp_security_context_manager_v1";
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	struct msg m = { .n = 0 };
	uint32_t name;
	int fds[2] = { listen_fd, close_fd };
	int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

	snprintf(a.sun_path, sizeof a.sun_path, "%s", host);
	if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a))
		die("cannot reach the compositor at %s", host);

	put(&m, 2);				/* wl_display.get_registry */
	send_msg(s, 1, 1, &m, NULL, 0);
	put(&m, 3);				/* wl_display.sync */
	send_msg(s, 1, 0, &m, NULL, 0);
	if (!(name = roundtrip(s, 3, iface)))
		fail("the compositor has no security contexts");

	put(&m, name);				/* wl_registry.bind */
	put_string(&m, iface);
	put(&m, 1);
	put(&m, 4);
	send_msg(s, 2, 0, &m, NULL, 0);
	put(&m, 5);				/* manager.create_listener */
	send_msg(s, 4, 1, &m, fds, 2);
	put_string(&m, "org.kosmos.capsule");	/* context.set_sandbox_engine */
	send_msg(s, 5, 1, &m, NULL, 0);
	put_string(&m, app);			/* context.set_app_id */
	send_msg(s, 5, 2, &m, NULL, 0);
	send_msg(s, 5, 4, &m, NULL, 0);		/* context.commit */
	send_msg(s, 5, 0, &m, NULL, 0);		/* context.destroy */
	put(&m, 6);				/* wl_display.sync */
	send_msg(s, 1, 0, &m, NULL, 0);
	roundtrip(s, 6, NULL);
	close(s);
}

/* --- the capsule -------------------------------------------------------- */

struct capsule {
	const char *name, *home, *user;
	char top[PATH_MAX];		/* /opt/capsule/<name> */
	char base[PATH_MAX];		/* the folder held open: root/ */
	struct conf c;
	const char *wayland;		/* WAYLAND_DISPLAY of the host */
	int close_fd;			/* for the security context */
};

static void make_dev(const struct capsule *b)
{
	static const char *nodes[] = {
		"null", "zero", "full", "random", "urandom", "tty",
	};
	size_t i;

	mnt("tmpfs", NEW "/dev", "tmpfs", MS_NOSUID, "mode=755");
	for (i = 0; i < sizeof nodes / sizeof *nodes; i++) {
		empty_file(path(NEW "/dev/%s", nodes[i]));
		bindm(path("/dev/%s", nodes[i]), path(NEW "/dev/%s", nodes[i]),
		     0);
	}
	if (symlink("/proc/self/fd", NEW "/dev/fd") ||
	    symlink("/proc/self/fd/0", NEW "/dev/stdin") ||
	    symlink("/proc/self/fd/1", NEW "/dev/stdout") ||
	    symlink("/proc/self/fd/2", NEW "/dev/stderr") ||
	    symlink("pts/ptmx", NEW "/dev/ptmx"))
		die("links in /dev");
	dir(NEW "/dev/pts", 0755, 0, 0);
	mnt("devpts", NEW "/dev/pts", "devpts", MS_NOSUID | MS_NOEXEC,
	    "newinstance,ptmxmode=0666,mode=620");
	dir(NEW "/dev/shm", 01777, 0, 0);
	mnt("tmpfs", NEW "/dev/shm", "tmpfs", MS_NOSUID | MS_NODEV,
	    "mode=1777");
	if (b->c.gpu && !access("/dev/dri", F_OK)) {
		dir(NEW "/dev/dri", 0755, 0, 0);
		bindm("/dev/dri", NEW "/dev/dri", 0);
	}
}

static void make_home(const struct capsule *b)
{
	char *data = strdup(path("%s/data/%u", b->top, (unsigned)uid));
	char *in = strdup(path(NEW "%s", b->home));
	struct stat st;
	int from, to;

	dir(path("%s/data", b->top), 0755, 0, 0);
	if (lstat(data, &st))
		dir(data, 0700, uid, gid);
	mnt("tmpfs", NEW "/home", "tmpfs", MS_NOSUID | MS_NODEV, "mode=755");
	dir(in, 0700, uid, gid);
	bindm(data, in, MS_NOSUID | MS_NODEV);

	if (!b->c.share[0])
		return;
	/* One folder of the real home that the capsule can see too. */
	as_user();
	mkdir(path("%s/%s", b->home, b->c.share), 0755);
	mkdir(path("%s/%s", in, b->c.share), 0755);
	as_root();
	from = user_fd(path("%s/%s", b->home, b->c.share), S_IFDIR);
	to = user_fd(path("%s/%s", in, b->c.share), S_IFDIR);
	if (from < 0 || to < 0)
		die("cannot share %s", b->c.share);
	bindm(strdup(fd_path(from)), fd_path(to), 0);
	close(from);
	close(to);
}

static void make_run(struct capsule *b)
{
	char *run = strdup(path("/run/user/%u", (unsigned)uid));
	char *in = strdup(path(NEW "%s", run));
	struct stat st;
	int fd;

	mnt("tmpfs", NEW "/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=755");
	dir(NEW "/run/user", 0755, 0, 0);
	dir(in, 0700, uid, gid);

	if ((b->c.wayland || b->c.audio) &&
	    (lstat(run, &st) || !S_ISDIR(st.st_mode) || st.st_uid != uid))
		fail("%s is missing or not yours", run);

	if (b->c.wayland) {
		struct sockaddr_un a = { .sun_family = AF_UNIX };
		struct stat sock;
		int s;

		if (!b->wayland || strchr(b->wayland, '/'))
			fail("WAYLAND_DISPLAY is not set to a socket name");
		snprintf(a.sun_path, sizeof a.sun_path, "%s/wayland-0", in);
		as_user();
		if (lstat(path("%s/%s", run, b->wayland), &sock) ||
		    !S_ISSOCK(sock.st_mode) || sock.st_uid != uid)
			fail("%s is not your Wayland socket", b->wayland);
		s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 16))
			die("cannot make the Wayland socket of the capsule");
		security_context(path("%s/%s", run, b->wayland), s,
				 b->close_fd, b->name);
		close(s);
		as_root();
	}
	if (b->c.audio &&
	    (fd = user_fd(path("%s/pipewire-0", run), S_IFSOCK)) >= 0) {
		empty_file(path("%s/pipewire-0", in));
		bindm(fd_path(fd), path("%s/pipewire-0", in), 0);
		close(fd);
	}
}

static void build_root(struct capsule *b)
{
	static const char *etc[] = {
		"passwd", "group", "hosts", "resolv.conf", "localtime",
	};
	size_t i;

	mnt(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
	mnt("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, "mode=755");
	dir(NEW, 0755, 0, 0);
	bindm(path("%s/root", b->base), NEW, MS_RDONLY | MS_NOSUID | MS_NODEV);

	mnt("proc", NEW "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC,
	    NULL);
	make_dev(b);
	if (b->c.gpu)
		bindm("/sys", NEW "/sys", MS_RDONLY | MS_NOSUID | MS_NODEV);
	make_home(b);
	make_run(b);
	for (i = 0; i < sizeof etc / sizeof *etc; i++)
		if (!access(path("/etc/%s", etc[i]), F_OK))
			bindm(path("/etc/%s", etc[i]),
			     path(NEW "/etc/%s", etc[i]), MS_RDONLY);
	mnt("tmpfs", NEW "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777");

	if (chdir(NEW) || syscall(SYS_pivot_root, ".", ".") ||
	    umount2(".", MNT_DETACH) || chdir("/"))
		die("pivot_root");
}

static pid_t child;

static void forward(int sig)
{
	if (child > 0)
		kill(child == 1 ? -1 : child, sig);
}

static void forward_signals(void)
{
	static const int sigs[] = { SIGHUP, SIGINT, SIGQUIT, SIGTERM };
	struct sigaction sa = { .sa_handler = forward };
	size_t i;

	for (i = 0; i < sizeof sigs / sizeof *sigs; i++)
		sigaction(sigs[i], &sa, NULL);
}

/* The environment of the capsule starts empty. */
static void set_env(const struct capsule *b, char **keep, int nkeep)
{
	char *p;
	int i;

	clearenv();
	setenv("HOME", b->home, 1);
	setenv("USER", b->user, 1);
	setenv("LOGNAME", b->user, 1);
	setenv("PATH", "/usr/bin:/bin", 1);
	setenv("XDG_RUNTIME_DIR", path("/run/user/%u", (unsigned)uid), 1);
	if (b->c.wayland)
		setenv("WAYLAND_DISPLAY", "wayland-0", 1);
	for (i = 0; i < nkeep; i++)
		putenv(keep[i]);
	for (i = 0; i < b->c.nenv; i++)
		if ((p = strchr(b->c.env[i], '=')))
			putenv(b->c.env[i]);
}

/*
 * The capsule keeps none of the groups of the user (wheel, seat, audio...),
 * except those that open the graphics devices when it may use them.
 */
static void limit_groups(int gpu)
{
	gid_t have[NGROUPS_MAX], keep[8];
	int n = getgroups(NGROUPS_MAX, have), nkeep = 0, i, k;
	struct dirent *e;
	struct stat st;
	DIR *d;

	if (n < 0)
		die("getgroups");
	if (gpu && (d = opendir("/dev/dri"))) {
		while ((e = readdir(d))) {
			if (e->d_name[0] == '.' ||
			    stat(path("/dev/dri/%s", e->d_name), &st) ||
			    !S_ISCHR(st.st_mode))
				continue;
			for (i = 0; i < n && have[i] != st.st_gid; i++)
				;
			for (k = 0; k < nkeep && keep[k] != st.st_gid; k++)
				;
			if (i < n && k == nkeep && nkeep < 8)
				keep[nkeep++] = st.st_gid;
		}
		closedir(d);
	}
	if (setgroups(nkeep, keep))
		die("setgroups");
}

/*
 * Copy the program's messages, leaving out the lines that contain `text`:
 * the complaints of a program that looks for something no capsule has, such as
 * dbus. The line Waterfox adds right after such a message and the empty
 * lines before it go with it. Everything else passes as it is.
 */
static void filter(int fd, const char *text)
{
	FILE *in = fdopen(fd, "r");
	char *line = NULL;
	size_t size = 0;
	ssize_t n;
	int dropped = 0, empty = 0;

	/* Stay until the program is gone, so that no last words are lost. */
	signal(SIGHUP, SIG_IGN);
	signal(SIGINT, SIG_IGN);
	signal(SIGTERM, SIG_IGN);
	while (in && (n = getline(&line, &size, in)) > 0) {
		if (!strcmp(line, "\n")) {
			empty++;
		} else if (strstr(line, text)) {
			dropped = 1;
			empty = 0;
		} else if (!dropped || empty ||
			   strncmp(line, ": 'glib warning'", 16)) {
			dropped = 0;
			for (; empty; empty--)
				fputc('\n', stderr);
			fwrite(line, 1, n, stderr);
		}
	}
	_exit(0);
}

/* Start filter(), and return where the program must write its messages. */
static int quiet_pipe(const char *text)
{
	int fd[2];
	pid_t pid;

	if (pipe2(fd, O_CLOEXEC) || (pid = fork()) < 0)
		die("quiet");
	if (!pid) {
		close(fd[1]);
		filter(fd[0], text);
	}
	close(fd[0]);
	return fd[1];
}

/* PID 1 of the capsule: build it, start the program, reap them all. */
static int capsule_init(struct capsule *b, char **argv, char **keep, int nkeep)
{
	int status, code = 1, out = -1;
	pid_t pid, program;

	if (prctl(PR_SET_PDEATHSIG, SIGKILL))
		die("prctl");
	build_root(b);
	if (sethostname("capsule", 7))
		die("hostname");
	/* Without the terminal, the capsule cannot type into it. */
	setsid();
	limit_groups(b->c.gpu);
	if (setresgid(gid, gid, gid) || setresuid(uid, uid, uid))
		die("cannot drop privileges");
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
		die("no_new_privs");
	/* dropping privileges cleared it */
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	syscall(SYS_close_range, 3u, ~0u, 0u);
	set_env(b, keep, nkeep);
	if (chdir(b->home))
		die("%s", b->home);

	if (b->c.quiet)
		out = quiet_pipe(b->c.quiet);
	program = fork();
	if (program < 0)
		die("fork");
	if (program == 0) {
		if (out >= 0 && dup2(out, 2) < 0)
			die("quiet");
		execv(b->c.run, argv);
		die("%s", b->c.run);
	}
	/* Only the program holds it now: filter() ends when the program does. */
	if (out >= 0)
		close(out);
	child = 1;		/* forward to everyone in the capsule */
	forward_signals();
	for (;;) {
		pid = wait(&status);
		if (pid < 0 && errno != EINTR)
			return code;
		if (pid == program)
			code = WIFEXITED(status) ? WEXITSTATUS(status)
						 : 128 + WTERMSIG(status);
	}
}

static int list(void)
{
	struct dirent *e;
	DIR *d = opendir(CAPSULES);

	if (!d)
		return 0;
	while ((e = readdir(d)))
		if (good_name(e->d_name))
			puts(e->d_name);
	closedir(d);
	return 0;
}

int main(int argc, char **argv)
{
	static const char *kept[] = { "LANG", "LC_ALL", "LC_CTYPE" };
	static struct capsule b;
	char *keep[3];
	int nkeep = 0, status, pipefd[2], base;
	const char *now;
	struct passwd *pw;
	struct stat st;
	size_t i;

	/* Never let a file opened as root land on stdin, stdout or stderr. */
	do {
		status = open("/dev/null", O_RDWR);
		if (status < 0)
			exit(1);
	} while (status <= 2);
	close(status);

	uid = getuid();
	gid = getgid();
	if (argc < 2)
		return list();
	/* No capsule can have this name. Nothing is done as root for it. */
	if (argc == 3 && !strcmp(argv[1], "--check")) {
		if (setresgid(gid, gid, gid) || setresuid(uid, uid, uid))
			die("cannot drop privileges");
		read_conf(argv[2], argv[2], &b.c);
		return 0;
	}
	if (uid == 0)
		fail("run it as a user, not as root");
	if (geteuid() != 0)
		fail("it must be installed setuid root");
	if (!good_name(argv[1]))
		fail("no such capsule");
	b.name = argv[1];
	snprintf(b.top, sizeof b.top, CAPSULES "/%s", b.name);

	if (!(pw = getpwuid(uid)))
		fail("who are you?");
	b.user = strdup(pw->pw_name);
	b.home = strdup(pw->pw_dir);
	if (strncmp(b.home, "/home/", 6) || strchr(b.home + 6, '/') ||
	    !good_name(b.home + 6))
		fail("only homes like /home/name are supported");

	/* Read what is wanted from the environment before clearing it. */
	b.wayland = getenv("WAYLAND_DISPLAY");
	for (i = 0; i < 3; i++) {
		const char *v = getenv(kept[i]);
		char *e;

		if (v && asprintf(&e, "%s=%s", kept[i], v) > 0)
			keep[nkeep++] = e;
	}

	check_owned_by_root("/opt", "/opt", S_IFDIR);
	check_owned_by_root(CAPSULES, CAPSULES, S_IFDIR);
	check_owned_by_root(b.top, b.top, S_IFDIR);
	umask(022);

	/* The compositor closes the capsule's socket when this pipe breaks. */
	if (pipe2(pipefd, O_CLOEXEC))
		die("pipe");
	b.close_fd = pipefd[0];

	if (unshare(CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWIPC | CLONE_NEWUTS))
		die("cannot create the namespaces");

	/*
	 * Hold the folder open: kpm may swap current/ at any moment, and
	 * what is read and what is mounted must be the same one. Opened
	 * after unshare(), so that it can be mounted from here.
	 */
	now = strdup(path("%s/current", b.top));
	base = open(now, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (base < 0 || flock(base, LOCK_SH) || fstat(base, &st))
		die("%s", b.name);
	if (st.st_uid != 0 || (st.st_mode & 022))
		fail("%s must belong to root and only root may write it", now);
	snprintf(b.base, sizeof b.base, "%s", fd_path(base));
	check_owned_by_root(path("%s/root", b.base), path("%s/root", now),
			    S_IFDIR);
	check_owned_by_root(path("%s/capsule.conf", b.base),
			    path("%s/capsule.conf", now), S_IFREG);
	read_conf(path("%s/capsule.conf", b.base),
		  path("%s/capsule.conf", now), &b.c);
	child = fork();
	if (child < 0)
		die("fork");
	if (child == 0) {
		close(pipefd[1]);
		/* argv[0] is the program, then what the user added. */
		argv[1] = b.c.run;
		return capsule_init(&b, argv + 1, keep, nkeep);
	}
	close(pipefd[0]);
	if (setresgid(gid, gid, gid) || setresuid(uid, uid, uid))
		die("cannot drop privileges");
	forward_signals();
	while (waitpid(child, &status, 0) < 0)
		if (errno != EINTR)
			die("wait");
	return WIFEXITED(status) ? WEXITSTATUS(status)
				 : 128 + WTERMSIG(status);
}
