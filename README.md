# Kosmos Linux recipes

Recipes for `kpm`, the Kosmos package manager. One directory per package:

| File | What it holds |
|---|---|
| `version` | One line, e.g. `2.23` |
| `source` | One `url sum` per line (md5 or sha256), or a path inside the recipe (`files/foo.c`). A third word, `keep`, leaves an archive packed |
| `depends` | Optional, one package name per line |
| `makedepends` | Optional, the same, for what only the build needs |
| `build` | `sh -e` script run in the unpacked source; `$1` is DESTDIR |
| `post-install` | Optional `sh -e` script run in `/` after installing; `$KPM_OLD` is the version it replaces |
| `keep-old` | Optional, empty: an upgrade keeps the files of the version before (the kernel) |
| `no-strip` | Optional, empty: leave the debugging symbols in |

Files under `/etc` that you changed are never overwritten: kpm writes the
new copy as `<file>.new`.

On the system the recipes live in `/var/db/kosmos/repo`. To get them there
without git:

```
ncp https://github.com/joannoguesss/kosmos-repo/archive/main.tar.gz
doas tar -xf main.tar.gz -C /var/db/kosmos/repo --strip-components=1
```

## The base system

`base` has no files: its `depends` is the whole Linux From Scratch 12.4
(SysVinit) base in install order, plus the kernel. Recipes do not list
base packages in their own `depends`.

To make a whole new Kosmos in a directory, from a running one:

```
doas sh /var/db/kosmos/repo/mkroot /mnt/new
```

It needs the build tools that `base` itself brings (gcc, make, meson...).
About an hour and a half on a ThinkPad L480. GRUB, the disk's `/etc/fstab`,
`/etc/localtime` and the root password are left to do by hand.

On a running system, `kpm install` of a base package replaces files in use
(libc, the shell, the kernel). Try it with `mkroot` first.

- The test suites are not run.
- `linux` is one kernel for any 64-bit PC, and `microcode` has the fixes for
  Intel and AMD processors. The firmware is not in `base`: each computer
  takes its own, `doas kpm install $(hwreport firmware)`.
- `iwlwifi-firmware` and `i915-firmware` are only for the kernel of 0.3
  (6.16.1-kosmos4), which cannot read compressed firmware. Keep them while it
  is GRUB's "previous kernel".
- `git` carries its own small libcurl inside, for https. There is no
  `curl` package.
- `grub` is the UEFI version, and never writes to the disk's boot loader.
- `gmp` (and with it `mpfr` and `mpc`) and `libffi` are built for any
  64-bit PC, not for the CPU they are compiled on.

## Making a release

`mkrelease` builds every package in a clean Kosmos, in two rounds, and
writes the index to sign. See the top of the script.

## Packages

Base: see [base/depends](base/depends).

On top of it: alsa-lib, alsa-utils, battery, cpio, dhcpcd, dosfstools,
fastfetch, firewall, git, glib, gravity, kosmos-release, kpm,
libburn, libisoburn, libisofs, libmnl, libnftnl, libnl, libtasn1, lidd,
lua, make-ca, mtools, nano, ncp, net, nftables, ntp, opendoas, openssh,
p11-kit, pcre2, pipewire, pixman, qemu, squashfs-tools, usb, which,
wireplumber, wpa_supplicant, zram.

Firmware and hardware: hwreport, microcode, wireless-regdb, sof-firmware,
linux-firmware-amd, linux-firmware-amps, linux-firmware-broadcom,
linux-firmware-intel, linux-firmware-mediatek, linux-firmware-qualcomm,
linux-firmware-realtek.

For the installer and encrypted disks: cryptsetup, device-mapper,
efibootmgr, efivar, kosmos-crypt, popt.

Program capsules (`kpm install waterfox`): capsule.

The desktop (install `kosmos-desktop`, which brings the rest): alsa-ucm-conf, bright,
cairo, fcft, font-ibm-vga, fontconfig, foot, freetype, fribidi, fuzzel,
harfbuzz, json-c, kbar, kosmos-desktop, kosmos-explorer, libdisplay-info,
libdrm, libevdev, libinput, libpng, libxkbcommon, mesa, pango, seatd, sway, swaybg, swaylock,
utf8proc, wayland, wlroots, xkeyboard-config.

Who uses it must be in the groups `audio`, `video` and `seat`, and have
these lines at the end of `~/.bash_profile`:

```
export XDG_RUNTIME_DIR=/run/user/$(id -u)
pipewire-start
if [ "$(tty)" = /dev/tty1 ] && sway-start -w; then exec sway-start; fi
```

Copy `/usr/share/kosmos/grub.cfg` to `/boot/grub/grub.cfg` for the menu of
this version: its "previous kernel" entry loads the same early files as the
first one.

`kosmos-explorer` is written in Rust. Its recipe downloads the official
compiler, uses it and throws it away: Kosmos has no Rust.

Only to build the desktop: cmake, hwdata, llvm, mesa-clc, python-mako,
python-yaml, scdoc, spirv-headers, spirv-llvm-translator, spirv-tools,
tllist, wayland-protocols.
