/*
 * usb - mount and unmount USB drives as a normal user.
 *
 * Usage: usb                 list the drives and where they are
 *        usb mount [name]    mount on /media/<label>
 *        usb umount [name]   unmount; then it can be unplugged
 *
 * The name (sdb1, or the label) is only needed when there are several.
 *
 * It is setuid root, because only root can mount, so it does little:
 * it only takes drives that hang from a USB port, only mounts below
 * /media, never obeys setuid files or devices on the drive, and only
 * works for root and for the group wheel.
 */

#define _GNU_SOURCE
#include <blkid/blkid.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <mntent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define BLOCK  "/sys/class/block"
#define MEDIA  "/media"
#define GROUP  "wheel"
#define MAX    32

struct drive {
	char name[64];          /* sdb1 */
	char label[64];         /* safe to use as a file name */
	char type[32];          /* file system, "" if unknown */
	char where[PATH_MAX];   /* mount point, "" if not mounted */
	unsigned long long bytes;
	int gone;               /* unplugged without unmounting */
};

static struct drive drives[MAX];
static int ndrives;

static int allowed(void)
{
	struct group *g;
	gid_t list[256];
	int i, n;

	if (getuid() == 0)
		return 1;
	g = getgrnam(GROUP);
	if (!g)
		return 0;
	if (getgid() == g->gr_gid)
		return 1;
	n = getgroups(256, list);
	for (i = 0; i < n; i++)
		if (list[i] == g->gr_gid)
			return 1;
	return 0;
}

static unsigned long long sys_num(const char *name, const char *file)
{
	char path[PATH_MAX];
	unsigned long long n = 0;
	FILE *f;

	snprintf(path, sizeof(path), BLOCK "/%s/%s", name, file);
	f = fopen(path, "r");
	if (f) {
		if (fscanf(f, "%llu", &n) != 1)
			n = 0;
		fclose(f);
	}
	return n;
}

/* 1 if the block device hangs from a USB port. */
static int is_usb(const char *name)
{
	char path[PATH_MAX], real[PATH_MAX], *p;

	snprintf(path, sizeof(path), BLOCK "/%s", name);
	if (!realpath(path, real))
		return 0;
	for (p = real; (p = strstr(p, "/usb")); p += 4)
		if (isdigit((unsigned char)p[4]))
			return 1;
	return 0;
}

/* 1 if a whole disk has partitions: those are the drives, not it. */
static int has_partitions(const char *name)
{
	char path[PATH_MAX];
	struct dirent *e;
	struct stat st;
	DIR *d;
	int found = 0;

	snprintf(path, sizeof(path), BLOCK "/%s", name);
	d = opendir(path);
	while (d && !found && (e = readdir(d))) {
		if (strncmp(e->d_name, name, strlen(name)) != 0)
			continue;
		snprintf(path, sizeof(path), BLOCK "/%s/%s/partition", name,
			e->d_name);
		found = stat(path, &st) == 0;
	}
	if (d)
		closedir(d);
	return found;
}

/* Open the device, making sure that it is the one sysfs talks about. */
static int open_drive(const char *name)
{
	char path[PATH_MAX];
	unsigned maj, min;
	struct stat st;
	FILE *f;
	int fd, ok;

	snprintf(path, sizeof(path), BLOCK "/%s/dev", name);
	f = fopen(path, "r");
	if (!f)
		return -1;
	ok = fscanf(f, "%u:%u", &maj, &min) == 2;
	fclose(f);
	if (!ok)
		return -1;
	snprintf(path, sizeof(path), "/dev/%s", name);
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) < 0 || !S_ISBLK(st.st_mode) ||
	    st.st_rdev != makedev(maj, min)) {
		close(fd);
		return -1;
	}
	return fd;
}

/* The label comes from the drive: keep only what a name should have. */
static void safe_label(char *dst, size_t size, const char *src)
{
	size_t n = 0;

	for (; *src && n < size - 1; src++) {
		unsigned char c = (unsigned char)*src;

		if (isalnum(c) || c == '-' || c == '_' || (c == '.' && n))
			dst[n++] = (char)c;
		else if (c == ' ' && n)
			dst[n++] = '_';
	}
	while (n && dst[n - 1] == '_')
		n--;
	dst[n] = '\0';
}

static void probe(struct drive *d)
{
	const char *v;
	blkid_probe pr;
	int fd = open_drive(d->name);

	if (fd < 0)
		return;
	pr = blkid_new_probe();
	if (pr && blkid_probe_set_device(pr, fd, 0, 0) == 0) {
		blkid_probe_enable_superblocks(pr, 1);
		blkid_probe_set_superblocks_flags(pr,
			BLKID_SUBLKS_TYPE | BLKID_SUBLKS_LABEL);
		if (blkid_do_safeprobe(pr) == 0) {
			if (blkid_probe_lookup_value(pr, "TYPE", &v, NULL) == 0)
				snprintf(d->type, sizeof(d->type), "%s", v);
			if (blkid_probe_lookup_value(pr, "LABEL", &v, NULL) == 0)
				safe_label(d->label, sizeof(d->label), v);
		}
	}
	if (pr)
		blkid_free_probe(pr);
	close(fd);
}

static struct drive *by_name(const char *name)
{
	int i;

	for (i = 0; i < ndrives; i++)
		if (strcmp(drives[i].name, name) == 0)
			return &drives[i];
	return NULL;
}

static int compare(const void *a, const void *b)
{
	return strcmp(((const struct drive *)a)->name,
		((const struct drive *)b)->name);
}

static void find_drives(void)
{
	DIR *dir = opendir(BLOCK);
	struct dirent *e;
	struct mntent *m;
	struct drive *d;
	FILE *f;

	while (dir && ndrives < MAX && (e = readdir(dir))) {
		if (e->d_name[0] == '.' || strlen(e->d_name) >= 64 ||
		    !is_usb(e->d_name) || sys_num(e->d_name, "size") == 0 ||
		    has_partitions(e->d_name))
			continue;
		d = &drives[ndrives++];
		strcpy(d->name, e->d_name);
		d->bytes = sys_num(d->name, "size") * 512;
		probe(d);
	}
	if (dir)
		closedir(dir);

	/* Where they are mounted, and what was unplugged while mounted. */
	f = setmntent("/proc/self/mounts", "r");
	while (f && (m = getmntent(f))) {
		char path[PATH_MAX];
		struct stat st;

		if (strncmp(m->mnt_fsname, "/dev/", 5) != 0)
			continue;
		d = by_name(m->mnt_fsname + 5);
		snprintf(path, sizeof(path), BLOCK "/%s", m->mnt_fsname + 5);
		if (!d && ndrives < MAX && strlen(m->mnt_fsname + 5) < 64 &&
		    strncmp(m->mnt_dir, MEDIA "/", sizeof(MEDIA)) == 0 &&
		    stat(path, &st) < 0) {
			d = &drives[ndrives++];
			strcpy(d->name, m->mnt_fsname + 5);
			d->gone = 1;
		}
		if (d && !d->where[0])
			snprintf(d->where, sizeof(d->where), "%s", m->mnt_dir);
	}
	if (f)
		endmntent(f);
	qsort(drives, (size_t)ndrives, sizeof(drives[0]), compare);
}

static void list(void)
{
	int i;

	if (!ndrives)
		puts("no USB drives");
	for (i = 0; i < ndrives; i++) {
		const struct drive *d = &drives[i];
		double gb = (double)d->bytes / 1e9;

		printf("%-6s", d->name);
		if (d->gone)
			printf("  unplugged");
		else
			printf("  %6.*f GB  %-6s  %s", gb < 10 ? 1 : 0, gb,
				d->type[0] ? d->type : "?",
				d->label[0] ? d->label : "-");
		printf("  %s\n", d->where[0] ? d->where : "not mounted");
	}
}

/* The drive the user means; mounted says which ones count. */
static struct drive *pick(const char *want, int mounted)
{
	struct drive *found = NULL;
	int i, n = 0;

	if (want && strncmp(want, "/dev/", 5) == 0)
		want += 5;
	for (i = 0; i < ndrives; i++) {
		struct drive *d = &drives[i];

		if (want ? strcmp(want, d->name) == 0 ||
		    (d->label[0] && strcmp(want, d->label) == 0) ||
		    (d->where[0] && strcmp(want, d->where) == 0) :
		    !!d->where[0] == mounted) {
			found = d;
			n++;
		}
	}
	if (n == 1)
		return found;
	if (n)
		fprintf(stderr, "usb: which one? Give its name:\n");
	else if (want)
		fprintf(stderr, "usb: no USB drive called %s\n", want);
	else
		fprintf(stderr, "usb: nothing to %s\n",
			mounted ? "unmount" : "mount");
	if (n)
		list();
	return NULL;
}

/* An empty directory of our own below /media. */
static int make_dir(const struct drive *d, char *path, size_t size)
{
	struct stat st;

	if (mkdir(MEDIA, 0755) < 0 && errno != EEXIST)
		return -1;
	snprintf(path, size, MEDIA "/%s", d->label[0] ? d->label : d->name);
	if (mkdir(path, 0755) == 0)
		return 0;
	/* Taken: another drive with that label, or cdrom and the like. */
	snprintf(path, size, MEDIA "/%s-%s", d->label[0] ? d->label : "usb",
		d->name);
	if (mkdir(path, 0755) == 0)
		return 0;
	/* Left over from a drive that was pulled out. */
	if (errno == EEXIST && lstat(path, &st) == 0 && S_ISDIR(st.st_mode) &&
	    rmdir(path) == 0 && mkdir(path, 0755) == 0)
		return 0;
	return -1;
}

static int do_mount(const char *want)
{
	struct drive *d = pick(want, 0);
	unsigned long flags = MS_NOSUID | MS_NODEV;
	char dev[80], path[PATH_MAX], opts[128] = "";
	const char *type;
	int fd, err;

	if (!d)
		return 1;
	if (d->where[0]) {
		printf("%s is already on %s\n", d->name, d->where);
		return 0;
	}
	type = d->type;
	if (strcmp(type, "vfat") == 0)
		/* These have no owners: everything is the user's. */
		snprintf(opts, sizeof(opts),
			"uid=%u,gid=%u,dmask=022,fmask=133,utf8,shortname=mixed",
			(unsigned)getuid(), (unsigned)getgid());
	else if (strcmp(type, "exfat") == 0)
		snprintf(opts, sizeof(opts),
			"uid=%u,gid=%u,dmask=022,fmask=133,iocharset=utf8",
			(unsigned)getuid(), (unsigned)getgid());
	else if (strcmp(type, "ext4") == 0 || strcmp(type, "ext3") == 0 ||
	    strcmp(type, "ext2") == 0) {
		/* The drive itself could ask for a panic on errors. */
		strcpy(opts, "errors=remount-ro");
		type = "ext4";
	} else if (strcmp(type, "iso9660") == 0)
		flags |= MS_RDONLY;
	else {
		fprintf(stderr, "usb: %s: cannot read a drive of type %s\n",
			d->name, type[0] ? type : "unknown");
		return 1;
	}
	if (sys_num(d->name, "ro"))
		flags |= MS_RDONLY;
	fd = open_drive(d->name);       /* still the same device? */
	if (fd < 0) {
		fprintf(stderr, "usb: %s: cannot open it\n", d->name);
		return 1;
	}
	close(fd);
	if (make_dir(d, path, sizeof(path)) < 0) {
		fprintf(stderr, "usb: %s: %s\n", path, strerror(errno));
		return 1;
	}
	snprintf(dev, sizeof(dev), "/dev/%s", d->name);
	if (mount(dev, path, type, flags, opts) < 0) {
		err = errno;
		/* A write-protected stick may not say so before. */
		if (err != EROFS || mount(dev, path, type, flags | MS_RDONLY,
		    opts) < 0) {
			fprintf(stderr, "usb: %s: %s\n", d->name,
				err == ENODEV ? "the kernel lacks this file system" :
				strerror(err));
			rmdir(path);
			return 1;
		}
		flags |= MS_RDONLY;
	}
	printf("%s%s\n", path, flags & MS_RDONLY ? " (read only)" : "");
	return 0;
}

static int do_umount(const char *want)
{
	struct drive *d = pick(want, 1);

	if (!d)
		return 1;
	if (!d->where[0]) {
		fprintf(stderr, "usb: %s is not mounted\n", d->name);
		return 1;
	}
	/* Whatever root mounted elsewhere is root's business. */
	if (strncmp(d->where, MEDIA "/", sizeof(MEDIA)) != 0 ||
	    strchr(d->where + sizeof(MEDIA), '/')) {
		fprintf(stderr, "usb: %s is on %s: use umount as root\n",
			d->name, d->where);
		return 1;
	}
	/* This waits until everything is written. */
	if (umount2(d->where, UMOUNT_NOFOLLOW) < 0) {
		fprintf(stderr, "usb: %s: %s\n", d->where, errno == EBUSY ?
			"in use: close its files and leave the directory" :
			strerror(errno));
		return 1;
	}
	rmdir(d->where);
	printf("%s unmounted%s\n", d->name,
		d->gone ? "" : ", you can unplug it");
	return 0;
}

int main(int argc, char *argv[])
{
	clearenv();
	umask(022);
	if (geteuid() != 0) {
		fprintf(stderr, "usb: must be installed setuid root\n");
		return 1;
	}
	if (!allowed()) {
		fprintf(stderr, "usb: only for the group " GROUP "\n");
		return 1;
	}
	if (argc == 1) {
		find_drives();
		list();
		return 0;
	}
	if (argc <= 3 && strcmp(argv[1], "mount") == 0) {
		find_drives();
		return do_mount(argv[2]);
	}
	if (argc <= 3 && strcmp(argv[1], "umount") == 0) {
		find_drives();
		return do_umount(argv[2]);
	}
	fprintf(stderr, "usage: usb [mount|umount [name]]\n");
	return 1;
}
