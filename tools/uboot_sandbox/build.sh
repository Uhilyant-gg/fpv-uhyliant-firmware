#!/bin/sh
# U-Boot v2015.01 (the camera's version) as a Linux program with the camera's memory map, default environment and a
# 16 MiB SPI NOR kept in a file: tools/two_copies starts the simulated camera with it.
# Usage: tools/uboot_sandbox/build.sh [DIR]   -> DIR/u-boot, DIR/u-boot.dtb (needs git, gcc, make, dtc)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-$HERE/../../work/uboot-sandbox}
COMMIT=92fa7f53f1f3f03296f8ffb14bdf1baefab83368 # tag v2015.01: git checks every byte against it

mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
stamp=$(cat "$HERE/uhiles-sandbox.patch" "$HERE/build.sh" | sha256sum | cut -d' ' -f1)
if [ -x "$OUT/u-boot" ] && [ "$(cat "$OUT/stamp" 2>/dev/null)" = "$stamp" ]; then
	echo "u-boot sandbox: $OUT/u-boot is up to date"
	exit 0
fi
src=$(mktemp -d)
trap 'rm -rf "$src"' EXIT
git -C "$src" init -q
git -C "$src" fetch -q --depth 1 https://github.com/u-boot/u-boot.git "$COMMIT"
git -C "$src" checkout -q FETCH_HEAD
[ "$(git -C "$src" rev-parse HEAD)" = "$COMMIT" ]
git -C "$src" apply "$HERE/uhiles-sandbox.patch"
# The code is from 2015: today's compiler warns a lot and keeps «common» symbols apart unless told otherwise.
make -C "$src" sandbox_defconfig NO_SDL=1 >/dev/null 2>&1
if ! make -C "$src" -j"$(nproc)" NO_SDL=1 KCFLAGS="-fcommon -w -include asm/errno.h" HOSTCFLAGS="-fcommon -w -O2" \
	>"$OUT/build.log" 2>&1; then
	tail -30 "$OUT/build.log" >&2
	exit 1
fi
cp "$src/u-boot" "$src/u-boot.dtb" "$OUT/"
echo "$stamp" >"$OUT/stamp"
echo "u-boot sandbox: $OUT/u-boot"
