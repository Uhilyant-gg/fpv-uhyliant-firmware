#!/bin/sh
# Builds Uhiles, the FPV Uhyliant camera firmware, from the pinned OpenIPC tree (openipc.lock) and our additions (uhyliant/).
#
#   ./build.sh                  ssc30kq_uhyliant (our image: Waybeam, no Majestic)
#   BOARD=ssc30kq_lite ./build.sh   the official lite image from the same pinned tree (reference)
#
# Output: out/<board>/ with firmware.bin, the sysupgrade package, sizes and SHA-256 (tools/check_image.py).
set -eu

ROOT=$(cd "$(dirname "$0")" && pwd)
# Buildroot refuses a PATH with spaces (WSL adds the Windows one): keep only the parts without.
PATH=$(echo "$PATH" | tr ':' '
' | grep -v ' ' | paste -sd: -)
export PATH
. "$ROOT/openipc.lock"
BOARD=${BOARD:-ssc30kq_uhyliant}
SRC=${SRC:-$ROOT/work/openipc}
DL=${BR2_DL_DIR:-$ROOT/work/dl}
OUT=$ROOT/out/$BOARD
export BR2_DL_DIR="$DL"

say() { echo "== $*"; }

# 1. The OpenIPC tree at the pinned commit, clean.
if [ ! -d "$SRC/.git" ]; then
	mkdir -p "$SRC"
	git -C "$SRC" init -q
	git -C "$SRC" remote add origin https://github.com/OpenIPC/firmware.git
fi
say "OpenIPC $OPENIPC_COMMIT"
git -C "$SRC" fetch -q --depth 1 origin "$OPENIPC_COMMIT"
git -C "$SRC" checkout -q --force FETCH_HEAD
git -C "$SRC" clean -q -fdx -e output
test "$(git -C "$SRC" rev-parse HEAD)" = "$OPENIPC_COMMIT"

# 2. The toolchain: downloaded once, accepted only with the pinned SHA-256 (OpenIPC's release asset is replaced in
#    place when they rebuild it, so a changed file must stop the build, not slip in).
TC_DIR="$DL/toolchain-external-custom"
TC_FILE="$TC_DIR/$(basename "$TOOLCHAIN_URL")"
mkdir -p "$TC_DIR"
if [ ! -f "$TC_FILE" ] || ! echo "$TOOLCHAIN_SHA256  $TC_FILE" | sha256sum -c --status; then
	say "toolchain download"
	curl -fsSL -o "$TC_FILE.part" "$TOOLCHAIN_URL"
	mv "$TC_FILE.part" "$TC_FILE"
fi
echo "$TOOLCHAIN_SHA256  $TC_FILE" | sha256sum -c --status || {
	echo "ERROR: toolchain SHA-256 differs from openipc.lock: $(sha256sum "$TC_FILE")" >&2
	exit 1
}

# 3. Our additions: packages into general/package (+ one `source` line each), our board defconfig with the pinned
#    kernel, late overlays / post-build hooks (they run after OpenIPC's own overlay, so ours win).
for dir in "$ROOT"/uhyliant/package/*/; do
	name=$(basename "$dir")
	rm -rf "$SRC/general/package/$name"
	cp -r "$dir" "$SRC/general/package/$name"
	echo "source \"\$BR2_EXTERNAL_GENERAL_PATH/package/$name/Config.in\"" >>"$SRC/general/package/Config.in"
done
for cfg in "$ROOT"/uhyliant/configs/*_defconfig; do
	sed -e "s/@LINUX_COMMIT@/$LINUX_COMMIT/g" "$cfg" >"$SRC/br-ext-chip-sigmastar/configs/$(basename "$cfg")"
done
cat "$ROOT/uhyliant/late-overlays.list" >>"$SRC/general/scripts/late-overlays.list"
cat "$ROOT/uhyliant/late-post-build-hooks.list" >>"$SRC/general/scripts/late-post-build-hooks.list"
# Waybeam's HTTP API has no login: on our image it listens on the camera itself only, the station reaches it through
# our agent (HMAC). Applied to OpenIPC's own waybeam package (its pinned commit).
cat "$ROOT/uhyliant/waybeam-loopback.mk" >>"$SRC/general/package/waybeam/waybeam.mk"
# Picture-in-picture with a USB camera: our module in the Waybeam tree (uhyliant/waybeam/apply.py, after patching).
cp -r "$ROOT/uhyliant/waybeam" "$SRC/general/package/waybeam/uhyliant"
cat "$ROOT/uhyliant/waybeam-pip.mk" >>"$SRC/general/package/waybeam/waybeam.mk"
# Video to an IPv6 address (owner, 2026-12-08): our patch to Waybeam's output socket.
cp "$ROOT/uhyliant/waybeam-ipv6.patch" "$SRC/general/package/waybeam/uhyliant/"
cat "$ROOT/uhyliant/waybeam-ipv6.mk" >>"$SRC/general/package/waybeam/waybeam.mk"

# The encoder driver's rate window (bench 2.1.48: the bitrate collapsed): 1 s, not 25 s (uhyliant/waybeam/mhal_vbv.py).
case "$BOARD" in *uhyliant*) python3 "$ROOT/uhyliant/waybeam/mhal_vbv.py" "$SRC/general/package/sigmastar-osdrv-infinity6e/files/kmod/mhal.ko" ;; esac

# OpenIPC's packages «HEAD»: our pinned commits instead.
pin() {
	grep -q "^$2_VERSION = HEAD\$" "$SRC/general/package/$1/$1.mk"
	sed -i "s/^$2_VERSION = HEAD\$/$2_VERSION = $3/" "$SRC/general/package/$1/$1.mk"
}
pin ipctool IPCTOOL "$IPCTOOL_COMMIT"
pin sigmastar-osdrv-sensors SIGMASTAR_OSDRV_SENSORS "$SENSORS_COMMIT"
pin yaml-cli YAML_CLI "$YAML_CLI_COMMIT"

# 4. Build. Reproducible: fixed timestamps for every file in the image.
export SOURCE_DATE_EPOCH=$(git -C "$SRC" log -1 --format=%ct)
export GIT_HASH=$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo local)
# GITHUB_VERSION («uhiles+<hash>», under the login banner); BUILD_ID/BUILD_OPTION stay «uhyliant» (the station reads them).
export GIT_BRANCH=uhiles
export BUILD_ID="uhyliant-$GIT_HASH"
# The version = the station's (owner 2026-12-15: «версії прошивки камери і прошивки станції мають збігатися»): a commit
# tagged vX.Y.Z builds Uhiles X.Y.Z (the station X.Y.Z pins it); any other build is 0.0.0-dev-<hash>, older than every
# release. Nothing to bump by hand any more (the old number in this file was forgotten twice: 0.2.9, 0.2.23).
TAG=$(git -C "$ROOT" tag --points-at HEAD 2>/dev/null | grep -E '^v[0-9]+\.[0-9]+\.[0-9]+$' | sort -V | tail -1 || true)
RELEASE=${TAG#v}
export UHYLIANT_VERSION=${UHYLIANT_VERSION:-${RELEASE:-0.0.0-dev-$GIT_HASH}}
# Every source is the listed one before anything is compiled (tools/check_downloads.py). A release is compiled anew,
# not taken from the compiler cache that other branches' runs fill.
if [ "$BOARD" = ssc30kq_uhyliant ]; then
	python3 "$ROOT/tools/check_downloads.py" prune "$DL" "$ROOT/downloads.sha256"
	say "sources"
	(cd "$SRC" && make BOARD="$BOARD" br-source)
	python3 "$ROOT/tools/check_downloads.py" check "$DL" "$ROOT/downloads.sha256"
fi
[ -z "$RELEASE" ] || export CCACHE_DISABLE=1
say "make BOARD=$BOARD"
(cd "$SRC" && make BOARD="$BOARD")
case "$BOARD" in *uhyliant*)
	for ko in "$SRC"/output/target/lib/modules/*/sigmastar/mhal.ko; do
		python3 "$ROOT/uhyliant/waybeam/mhal_vbv.py" --check "$ko" # an old one from an earlier build: make sigmastar-osdrv-infinity6e-dirclean
	done ;;
esac
# OpenIPC's rootfs script ignores a failed late hook: ours leaves UHYLIANT_VERSION in os-release only when it ran
# to the end, so a missing line stops here.
case "$BOARD" in *uhyliant*)
	grep -q '^UHYLIANT_VERSION=' "$SRC/output/target/usr/lib/os-release" || {
		echo "ERROR: our post-build hook did not finish (run it by hand: uhyliant/package/uhyliant-base/post-build.sh)" >&2
		exit 1
	}
	# The kernel must take the layout of two copies from its command line (linux-two-copies.patch): without that the
	# second copy would run on the first one's settings and root.
	cat "$SRC"/output/build/linux-*/drivers/mtd/split_layout.o | grep -aqF '(kernel_alt)' || {
		echo "ERROR: the kernel lacks linux-two-copies.patch" >&2
		exit 1
	} ;;
esac

# 5. Collect the result.
rm -rf "$OUT"
mkdir -p "$OUT"
cp "$SRC"/output/images/firmware.bin "$OUT"/
# The packages under our firmware's name (owner, 2026-12-08: «Uhiles»): openipc.<soc>-nor-uhyliant-split.tgz →
# uhiles.<soc>-nor-split.tgz. Only the file's name: the camera's sysupgrade reads what is inside.
# Three members more than OpenIPC's (its sysupgrade does not mind them): uhupgrade, the tool that makes two copies on a
# camera whose own firmware does not have it yet (and the sign that this image knows two copies), our version and the board
# (uhupgrade refuses an older image and another board's).
for f in "$SRC"/output/images/*.tgz; do
	pkg="$OUT/$(basename "$f" | sed 's/^openipc\.\(.*\)-nor-uhyliant/uhiles.\1-nor/')"
	parts=$(mktemp -d)
	tar -xzf "$f" -C "$parts"
	if [ -f "$SRC/output/target/usr/bin/uhupgrade" ]; then
		sh "$ROOT/tools/one_file.sh" "$SRC/output/target/usr/bin/uhupgrade" "$SRC/output/target/usr/share/uhyliant/uh.sh" \
			>"$parts/uhupgrade"
		chmod 755 "$parts/uhupgrade"
		sed -n 's/^UHYLIANT_VERSION=//p' "$SRC/output/target/usr/lib/os-release" >"$parts/uhversion"
		sed -n 's/^BUILD_PLATFORM=//p' "$SRC/output/target/usr/lib/os-release" | tr -d '"' >"$parts/uhplatform"
	fi
	tar -C "$parts" --owner=0 --group=0 -czf "$pkg" $(ls "$parts")
	rm -rf "$parts"
done
cp "$SRC"/output/target/usr/lib/os-release "$OUT"/os-release
python3 "$ROOT/tools/check_image.py" --board "$BOARD" --out "$OUT" --target "$SRC/output/target" ${RELEASE:+--version "$RELEASE"}
say "done: $OUT"
