# Kosmos Linux recipes

Recipes for `kpm`, the Kosmos package manager. One directory per package:

| File | What it holds |
|---|---|
| `version` | One line, e.g. `2.23` |
| `source` | One `url md5` per line, or a path inside the recipe (`files/foo.c`) |
| `depends` | Optional, one package name per line |
| `build` | `sh -e` script run in the unpacked source; `$1` is DESTDIR |
| `post-install` | Optional `sh -e` script run in `/` after installing |

Existing files under `/etc` are never overwritten: kpm writes the new copy
as `<file>.new`.

On the system the recipes live in `/var/db/kosmos/repo`. To get them there
without git (Kosmos has no curl, so git cannot clone over HTTPS):

```
ncp https://github.com/joannoguesss/kosmos-repo/archive/main.tar.gz
doas tar -xf main.tar.gz -C /var/db/kosmos/repo --strip-components=1
```

Packages: alsa-lib, alsa-utils, cpio, dhcpcd, dosfstools, kosmos-release, kpm, libburn, libisoburn,
glib, libisofs, libnl, lua, libtasn1, lidd, make-ca, mtools, nano, ncp, net, opendoas,
openssh, p11-kit, pcre2, pipewire, pixman, qemu, squashfs-tools, which, wireplumber, wpa_supplicant.
