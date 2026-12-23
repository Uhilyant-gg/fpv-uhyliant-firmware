#!/bin/sh
# Three faulty packages for the day on the drone (two copies of the firmware), made from a good one of the build:
#   bad-kernel.tgz  the kernel does not match its own checksum: the loader must refuse it and start the good copy
#   bad-init.tgz    /init ends at once: the kernel panics, three starts, then the copy before
#   bad-video.tgz   no video: the trial is never confirmed, then the copy before
# Only for a camera that runs two copies already (uhupgrade status: layout=ab, state=ok).
# Usage: tools/two_copies/bad_packages.sh PACKAGE.tgz OUT_DIR   (Linux, root or fakeroot; needs squashfs-tools)
set -eu
PACKAGE=$(readlink -f "$1")
mkdir -p "$2"
OUT=$(cd "$2" && pwd)
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
mkdir "$W/good"
tar -xzf "$PACKAGE" -C "$W/good"
[ -f "$W/good/uhupgrade" ] || { echo "$PACKAGE knows no second copy" >&2; exit 1; }
image=$(basename "$(ls "$W"/good/firmware.bin.* | grep -v md5sum)")
kernel=$((64 + 0x$(head -c 16 "$W/good/$image" | tail -c 4 | od -An -tx1 | tr -d ' \n')))
rootfs=$(((kernel + 65535) / 65536 * 65536))
head -c $rootfs "$W/good/$image" >"$W/kernel"
tail -c +$((rootfs + 1)) "$W/good/$image" >"$W/rootfs"

pack() { # pack NAME IMAGE
	rm -rf "$W/new"
	cp -r "$W/good" "$W/new"
	cp "$2" "$W/new/$image"
	(cd "$W/new" && md5sum "$image" >"$image.md5sum" && echo "0.0.0-$1" >uhversion && tar -czf "$OUT/$1.tgz" -- *)
	echo "$OUT/$1.tgz: system $((($(wc -c <"$2") - rootfs) / 1024)) KiB of 5120"
}

changed() { # changed NAME FILE <the program put in its place
	rm -rf "$W/root"
	unsquashfs -q -n -d "$W/root" "$W/rootfs" >/dev/null
	[ -e "$W/root/$2" ] || { echo "no /$2 in the image" >&2; exit 1; }
	rm "$W/root/$2"
	cat >"$W/root/$2"
	chmod 755 "$W/root/$2"
	rm -f "$W/squash"
	mksquashfs "$W/root" "$W/squash" -comp xz -b 131072 -noappend -quiet -no-progress >/dev/null
	cat "$W/kernel" "$W/squash" >"$W/image"
	[ $(($(wc -c <"$W/image") - rootfs)) -le $((5120 * 1024)) ] || { echo "$1 does not fit a copy" >&2; exit 1; }
	pack "$1" "$W/image"
}

cp "$W/good/$image" "$W/image"
printf 'damaged on purpose' | dd of="$W/image" bs=1 seek=$((kernel / 2)) conv=notrunc 2>/dev/null
pack bad-kernel "$W/image"
printf '#!/bin/sh\nexit 1\n' | changed bad-init init
printf '#!/bin/sh\nsleep 5\nexit 1\n' | changed bad-video usr/bin/waybeam
