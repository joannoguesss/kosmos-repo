/*
 * kinit-crypt - the init of the initramfs of an encrypted Kosmos.
 *
 * 1. Mounts /dev, /proc and /sys.
 * 2. Loads the modules of /modules/list, if any.
 * 3. Loads the console keymap, so the passphrase is typed as chosen.
 * 4. Looks for the LUKS2 partition named by kosmos.luks= and has
 *    cryptsetup ask for the passphrase.
 * 5. Mounts it as the root and runs /sbin/init there.
 *
 * Static, only libc.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

/* After sys/wait.h: linux/keyboard.h pulls in a header that clashes. */
#include <linux/kd.h>
#include <linux/keyboard.h>

#define NAME    "kosmos-root"
#define MAPPED  "/dev/mapper/" NAME
#define NEWROOT "/newroot"
#define KEYMAP  "/etc/keymap.bin"
#define TRIES   30 /* seconds to wait for the disk */

/* Nothing to go on with: leave a shell, never a kernel panic. */
static void rescue(const char *why)
{
	fprintf(stderr, "kinit-crypt: %s\n", why);
	for (;;) {
		execl("/bin/sh", "sh", (char *)NULL);
		pause();
	}
}

static void load_modules(void)
{
	FILE *f = fopen("/modules/list", "r");
	char name[128], path[160];
	int fd;

	while (f && fscanf(f, "%127s", name) == 1) {
		snprintf(path, sizeof(path), "/modules/%s", name);
		fd = open(path, O_RDONLY);
		if (fd < 0 || syscall(SYS_finit_module, fd, "", 0) < 0)
			perror(path);
		if (fd >= 0)
			close(fd);
	}
	if (f)
		fclose(f);
}

/* The format "loadkeys --bkeymap" writes: magic, 256 flags, the maps. */
static void load_keymap(void)
{
	unsigned char flags[256];
	char magic[7];
	FILE *f = fopen(KEYMAP, "r");
	unsigned short val;
	struct kbentry e;
	int tty, map, key;

	if (!f)
		return;
	tty = open("/dev/console", O_RDWR | O_NOCTTY);
	if (tty >= 0 && fread(magic, 1, 7, f) == 7 &&
	    memcmp(magic, "bkeymap", 7) == 0 &&
	    fread(flags, 1, 256, f) == 256) {
		for (map = 0; map < 256; map++) {
			if (flags[map] != 1)
				continue;
			for (key = 0; key < 128; key++) {
				if (fread(&val, 2, 1, f) != 1)
					goto out;
				e.kb_table = (unsigned char)map;
				e.kb_index = (unsigned char)key;
				e.kb_value = val;
				ioctl(tty, KDSKBENT, &e);
			}
		}
	}
out:
	if (tty >= 0)
		close(tty);
	fclose(f);
}

static void luks_wanted(char *uuid, size_t size)
{
	char line[2048] = "", *p;
	FILE *f = fopen("/proc/cmdline", "r");

	uuid[0] = '\0';
	if (f && fgets(line, sizeof(line), f) &&
	    (p = strstr(line, "kosmos.luks=")))
		snprintf(uuid, size, "%.*s", (int)strcspn(p + 12, " \n"), p + 12);
	if (f)
		fclose(f);
}

/* A LUKS2 header: "LUKS" 0xba 0xbe, version 2, the UUID at byte 168. */
static int is_wanted(const char *dev, const char *uuid)
{
	unsigned char h[208];
	int fd = open(dev, O_RDONLY), ok = 0;

	if (fd < 0)
		return 0;
	if (read(fd, h, sizeof(h)) == (ssize_t)sizeof(h) &&
	    memcmp(h, "LUKS\xba\xbe", 6) == 0 && h[6] == 0 && h[7] == 2)
		ok = strncmp((char *)h + 168, uuid, 40) == 0;
	close(fd);
	return ok;
}

static int find_device(const char *uuid, char *dev, size_t size)
{
	DIR *d = opendir("/sys/class/block");
	struct dirent *de;
	int found = 0;

	while (d && !found && (de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		snprintf(dev, size, "/dev/%s", de->d_name);
		found = is_wanted(dev, uuid);
	}
	if (d)
		closedir(d);
	return found;
}

static int open_luks(const char *dev)
{
	pid_t pid = fork();
	int status;

	if (pid == 0) {
		/* There is no udev here: libdevmapper makes the node. */
		setenv("DM_DISABLE_UDEV", "1", 1);
		execl("/sbin/cryptsetup", "cryptsetup", "open", "--tries", "3",
		      "--allow-discards", dev, NAME, (char *)NULL);
		perror("cryptsetup");
		_exit(127);
	}
	return pid > 0 && waitpid(pid, &status, 0) == pid &&
	       WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void move(const char *from, const char *to)
{
	if (mount(from, to, NULL, MS_MOVE, NULL) < 0)
		perror(to);
}

int main(int argc, char *argv[])
{
	char uuid[64], dev[300];
	int i;

	(void)argc;
	mkdir("/dev", 0755);
	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mkdir("/run", 0755);
	mkdir(NEWROOT, 0755);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("tmpfs", "/run", "tmpfs", 0, "mode=0755");
	load_modules();
	load_keymap();

	luks_wanted(uuid, sizeof(uuid));
	if (!uuid[0])
		rescue("no kosmos.luks= on the command line");
	for (i = 0; !find_device(uuid, dev, sizeof(dev)); i++) {
		if (i == TRIES)
			rescue("the encrypted partition is not there");
		sleep(1);
	}

	/* Keep kernel messages off the passphrase prompt. */
	i = open("/proc/sys/kernel/printk", O_WRONLY);
	if (i >= 0) {
		if (write(i, "3\n", 2) != 2)
			perror("printk");
		close(i);
	}
	printf("\nKosmos Linux: the disk is encrypted.\n");
	fflush(stdout);
	while (!open_luks(dev))
		sleep(2);

	if (mount(MAPPED, NEWROOT, "ext4", MS_RDONLY, NULL) < 0)
		rescue("cannot mount the root file system");
	move("/dev", NEWROOT "/dev");
	move("/proc", NEWROOT "/proc");
	move("/sys", NEWROOT "/sys");
	move("/run", NEWROOT "/run");
	if (chdir(NEWROOT) < 0 || mount(".", "/", NULL, MS_MOVE, NULL) < 0 ||
	    chroot(".") < 0 || chdir("/") < 0)
		rescue("cannot switch to the root file system");
	argv[0] = "/sbin/init";
	execv("/sbin/init", argv);
	rescue("cannot run /sbin/init");
	return 1;
}
