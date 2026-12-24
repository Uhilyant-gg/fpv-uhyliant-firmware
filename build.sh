#!/bin/sh
# Builds Uhiles, the FPV Uhyliant camera firmware, from the pinned OpenIPC tree (openipc.lock) and our additions (uhyliant/).
#
#   ./build.sh                  ssc30kq_uhyliant (our image: Waybeam, no Majestic)
#   BOARD=<board> ./build.sh    another camera of uhyliant/boards/ (tools/boards.py list); «experimental» = not checked
#                               on hardware: never tagged, never released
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
# The board, its chip family's pins and kernel (uhyliant/boards, uhyliant/families), checked before anything is built.
# An official OpenIPC board (…_lite) takes the family from our board of the same chip.
case "$BOARD" in
*uhyliant*) OURS=$BOARD ;;
*) OURS=${BOARD%%_*}_uhyliant ;;
esac
BOARD_ENV=$(python3 "$ROOT/tools/boards.py" env "$OURS")
eval "$BOARD_ENV"
FAMILY_DIR=$ROOT/uhyliant/families/$FAMILY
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
# Buildroot does not rebuild what another board's build left (its kernel, its drivers): start anew for another board.
if [ -d "$SRC/output" ] && [ "$(cat "$SRC/output/.uh-board" 2>/dev/null)" != "$BOARD" ]; then
	say "the last build was for another board: its output removed"
	rm -rf "$SRC/output"
fi
mkdir -p "$SRC/output"
echo "$BOARD" >"$SRC/output/.uh-board"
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
	echo "ERROR: toolchain SHA-256 differs from uhyliant/families/$FAMILY/family.conf: $(sha256sum "$TC_FILE")" >&2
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
# The family's kernel patches and fragments beside our base package, then the board's values into the @NAME@ marks of
# both (the IR-cut pins, the reset registers, the RAM kept for the last log).
cp "$FAMILY_DIR"/linux/* "$SRC/general/package/uhyliant-base/"
python3 "$ROOT/tools/boards.py" render "$OURS" "$SRC/general/package/uhyliant-base"
python3 "$ROOT/tools/boards.py" defconfig "$OURS" >"$SRC/br-ext-chip-$VENDOR/configs/${OURS}_defconfig"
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

# The encoder driver's rate window (bench 2.1.48: the bitrate collapsed): 1 s, not 25 s (families/infinity6e/mhal_vbv.py;
# a family without that file has nothing to patch).
case "$BOARD" in *uhyliant*)
	[ ! -f "$FAMILY_DIR/mhal_vbv.py" ] ||
		python3 "$FAMILY_DIR/mhal_vbv.py" "$SRC/general/package/$VENDOR-osdrv-$FAMILY/files/kmod/mhal.ko" ;;
esac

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
# A board nobody has checked on hardware never becomes a release (tools/check_image.py refuses its version too).
if [ -n "$RELEASE" ] && [ "$BOARD_STATE" != supported ]; then
	echo "ERROR: $BOARD is not checked on hardware: not built from a release tag" >&2
	exit 1
fi
export UHYLIANT_BOARD_STATE=$BOARD_STATE
export UHYLIANT_VERSION=${UHYLIANT_VERSION:-${RELEASE:-0.0.0-dev-$GIT_HASH}}
# Every source is the listed one before anything is compiled (tools/check_downloads.py). A release is compiled anew,
# not taken from the compiler cache that other branches' runs fill.
case "$BOARD" in *uhyliant*)
	python3 "$ROOT/tools/check_downloads.py" prune "$DL" "$ROOT/downloads.sha256"
	say "sources"
	(cd "$SRC" && make BOARD="$BOARD" br-source)
	python3 "$ROOT/tools/check_downloads.py" check "$DL" "$ROOT/downloads.sha256" ;;
esac
[ -z "$RELEASE" ] || export CCACHE_DISABLE=1
say "make BOARD=$BOARD"
(cd "$SRC" && make BOARD="$BOARD")
case "$BOARD" in *uhyliant*)
	[ ! -f "$FAMILY_DIR/mhal_vbv.py" ] || for ko in "$SRC"/output/target/lib/modules/*/sigmastar/mhal.ko; do
		python3 "$FAMILY_DIR/mhal_vbv.py" --check "$ko" # an old one from an earlier build: make sigmastar-osdrv-infinity6e-dirclean
	done ;;
esac
# OpenIPC's rootfs script ignores a failed late hook: ours leaves UHYLIANT_VERSION in os-release only when it ran
# to the end, so a missing line stops here.
case "$BOARD" in *uhyliant*)
	grep -q '^UHYLIANT_VERSION=' "$SRC/output/target/usr/lib/os-release" || {
		echo "ERROR: our post-build hook did not finish (run it by hand: uhyliant/package/uhyliant-base/post-build.sh)" >&2
		exit 1
	} ;;
esac

# 5. Collect the result.
rm -rf "$OUT"
mkdir -p "$OUT"
cp "$SRC"/output/images/firmware.bin "$OUT"/
# The packages under our firmware's name (owner, 2026-12-08: «Uhiles»): openipc.<soc>-nor-uhyliant-split.tgz →
# uhiles.<soc>-nor-split.tgz. Only the file's name: the camera's sysupgrade reads what is inside.
# A board not checked on hardware says so in the name.
MARK=
[ "$BOARD_STATE" = supported ] || MARK=.NOT-CHECKED-ON-HARDWARE
for f in "$SRC"/output/images/*.tgz; do
	cp "$f" "$OUT/$(basename "$f" | sed "s/^openipc\.\(.*\)-nor-uhyliant-split/uhiles.\1-nor-split$MARK/")"
done
cp "$SRC"/output/target/usr/lib/os-release "$OUT"/os-release
python3 "$ROOT/tools/check_image.py" --board "$BOARD" --out "$OUT" --target "$SRC/output/target" ${RELEASE:+--version "$RELEASE"}
say "done: $OUT"
