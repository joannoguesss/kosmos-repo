#!/bin/sh
# mkcapsule.sh <definition> <dir> - make a capsule in <dir>, normally
# /opt/capsule/<name>/new. As root. kpm runs it, and puts <dir> in place.
#
# A definition is a directory called <name> with: lock (Debian packages,
# url sha256), source (the program, url sha256), capsule.conf, <name>.desktop
# and files/ (copied over the capsule). <dir> gets root/, capsule.conf and share/.
# Downloads are kept beside it, in cache/.
set -eu
[ "$(id -u)" = 0 ] || { echo "mkcapsule.sh: run it as root" >&2; exit 1; }
[ $# = 2 ] || { echo "usage: mkcapsule.sh definition dir" >&2; exit 1; }
def=$(cd "$1" && pwd)
name=${def##*/}
case $2 in
/*) out=$2 ;;
*) echo "mkcapsule.sh: not a full path: $2" >&2; exit 1 ;;
esac
r=$out/root
# Downloads are kept inside the capsule, so that removing it removes them.
cache=${out%/*}/cache
umask 022
[ ! -e "$out" ] || { echo "mkcapsule.sh: $out is there already" >&2; exit 1; }
mkdir -p "$cache" "$out"

# get url sha256 - print the file, downloading it if it is not there
get() {
	f=$cache/${1##*/}
	if ! echo "$2  $f" | sha256sum -c --status 2>/dev/null; then
		echo "get ${1##*/}" >&2
		if command -v ncp >/dev/null 2>&1; then
			ncp -q -o "$f" "$1" < /dev/null
		else
			curl -fsSL -o "$f" "$1"
		fi
		echo "$2  $f" | sha256sum -c --status || {
			echo "mkcapsule.sh: wrong checksum: $1" >&2
			return 1
		}
	fi
	echo "$f"
}

# A merged /usr, as in Debian, so that no package replaces these links.
mkdir -p "$r/usr/bin" "$r/usr/sbin" "$r/usr/lib" "$r/usr/lib64"
for d in bin sbin lib lib64; do ln -s usr/$d "$r/$d"; done

while read -r url sum; do
	[ -n "$url" ] || continue
	f=$(get "$url" "$sum")
	data=$(ar t "$f" | grep '^data\.tar')
	case $data in
	*.xz) z=-J ;;
	*.zst) z=--zstd ;;
	*.gz) z=-z ;;
	*) z= ;;
	esac
	ar p "$f" "$data" | tar -x $z -C "$r" --keep-directory-symlink
done < "$def/lock"

while read -r url sum; do
	[ -n "$url" ] || continue
	f=$(get "$url" "$sum")
	mkdir -p "$r/opt"
	tar -xf "$f" -C "$r/opt" --no-same-owner
done < "$def/source"

[ ! -d "$def/files" ] || cp -R "$def/files/." "$r/"

# Places the launcher mounts on.
mkdir -p "$r/proc" "$r/dev" "$r/sys" "$r/run" "$r/tmp" "$r/home" "$r/etc"
for f in passwd group hosts resolv.conf localtime; do
	rm -f "$r/etc/$f"
	: > "$r/etc/$f"
done

# What the packages would do when installed, run inside the capsule. A capsule
# has only the tools its packages bring.
in_capsule() { chroot "$r" "$@"; }
has() { [ -x "$r$1" ]; }
a=/usr/lib/x86_64-linux-gnu
mkdir -p "$r/etc/ld.so.conf.d" "$r/etc/alsa/conf.d" "$r/var/cache/fontconfig"
printf '%s\n' "$a" /usr/local/lib > "$r/etc/ld.so.conf"
in_capsule /usr/sbin/ldconfig
! has /usr/bin/glib-compile-schemas ||
	in_capsule /usr/bin/glib-compile-schemas /usr/share/glib-2.0/schemas
! has $a/glib-2.0/gio-querymodules ||
	in_capsule $a/glib-2.0/gio-querymodules $a/gio/modules 2>/dev/null || true
loaders=$(cd "$r" && find usr/lib -name gdk-pixbuf-query-loaders | head -1)
[ -z "$loaders" ] || in_capsule "/$loaders" --update-cache
! has /usr/bin/update-mime-database ||
	in_capsule /usr/bin/update-mime-database /usr/share/mime
for f in 50-pipewire.conf 99-pipewire-default.conf; do
	[ ! -f "$r/usr/share/alsa/alsa.conf.d/$f" ] ||
		ln -sf "/usr/share/alsa/alsa.conf.d/$f" "$r/etc/alsa/conf.d/$f"
done
! has /usr/bin/fc-cache || in_capsule /usr/bin/fc-cache -s

# No dbus programs in a capsule; the library stays, programs are linked to it.
# And no sound server: the capsule talks to the one of the system.
rm -f "$r/usr/bin/gdbus" "$r"/usr/bin/pipewire* "$r"/usr/bin/pw-* \
	"$r"/usr/bin/spa-*

# The capsule belongs to root and nobody else may write it.
chown -R root:root "$r"
chmod -R go-w "$r"
find "$r" -type f -perm /6000 -exec chmod ug-s {} +

install -m644 "$def/capsule.conf" "$out/capsule.conf"
install -Dm644 "$def/$name.desktop" "$out/share/applications/$name.desktop"
# Downloads that the definition no longer lists are not kept.
for f in "$cache"/*; do
	grep -qF "/${f##*/} " "$def/lock" "$def/source" || rm -f "$f"
done
echo "MKCAPSULE-OK $name $(du -sh "$r" | cut -f1)"
