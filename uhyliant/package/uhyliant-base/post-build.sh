#!/bin/sh
# FPV Uhyliant post-build hook (after OpenIPC's own overlay and ours): modes, nothing that calls outside, the mark,
# Waybeam defaults for FPV.
set -eu
T=$1
chmod 600 "$T/etc/shadow"
# Every script of ours, by its name (uh…), and our own SSH start.
chmod 755 "$T"/etc/init.d/S??uh* "$T/etc/init.d/S50dropbear" "$T"/usr/bin/uh* "$T"/usr/share/udhcpc/default.script.d/uh*
# The boot never waits for internet time (audit 2.1.48, W2): OpenIPC's DHCP script asks NTP before it lets the network,
# SSH and the video start, up to 10 s without internet. uhtime asks in the background instead. Exactly this line, or the
# build stops: a changed script must be looked at.
grep -q '^[[:space:]]*timeout -k 2 10 ntpd -q -N -n$' "$T/usr/share/udhcpc/default.script"
sed -i '/^[[:space:]]*timeout -k 2 10 ntpd -q -N -n$/d' "$T/usr/share/udhcpc/default.script"
# Waybeam's log is appended to, so uhwbwatch can cut it while it is written (W15: /tmp is RAM).
grep -qF '"$DAEMON_PATH" > "$LOG_PATH" 2>&1 &' "$T/etc/init.d/S95waybeam"
sed -i 's|"$DAEMON_PATH" > "$LOG_PATH" 2>&1 &|: >"$LOG_PATH"; "$DAEMON_PATH" >>"$LOG_PATH" 2>\&1 \&|' "$T/etc/init.d/S95waybeam"
grep -qF '>>"$LOG_PATH" 2>&1 &' "$T/etc/init.d/S95waybeam"
# No NTP service (uhtime and the station set the clock), no first-login claim (there is no password to claim), no Majestic leftovers.
rm -f "$T/etc/init.d/S49ntpd" "$T/usr/sbin/openipc-claim"
# OpenIPC's own WireGuard start (wg_privkey etc. in the environment) is not ours: uhwg + S42uhwg replace it.
rm -f "$T/etc/init.d/S98wireguard" "$T/usr/sbin/wireguard" "$T/etc/wireguard.conf"
sed -i '\#^/usr/sbin/openipc-claim$#d' "$T/etc/shells" 2>/dev/null || true
# The mark the station reads (firmware_pin.release_ok): BUILD_OPTION is the variant (uhyliant).
grep -q '^BUILD_OPTION=uhyliant$' "$T/usr/lib/os-release"
# Waybeam: nothing sent anywhere until the station asks (the agent sets the address), no mDNS, FPV defaults, the
# microphone's sound beside the video.
# Snapshot on (owner, 2026-12-09): when the video is lost the station asks /api/v1/snapshot.jpg (127.0.0.1, over its
# key login) for a JPEG in place of the last video frame. The MJPEG channel is bound to the video's VPE port but
# encodes only while a request waits (StartRecvPic), so the live video pays nothing between requests.
# (No shutter limit here: Waybeam's IMX335 driver keeps the shutter at most 1/fps by itself.)
# Intra refresh instead of a full frame every second (owner, 2026-12-07: the 1 Hz stutter): resilience «uhyliant»
# (our preset, waybeam/apply.py; it owns the GOP), and qpDelta 0: Waybeam's −12 starves the full frame (2,2 KB
# against 8,9 KB on the owner's camera), so the one the station asks for after a loss came out blurred.
# The same keys, except the ones the station sets live (LIVE), go to /usr/share/uhyliant/waybeam-image.conf: S01uhforget
# writes them into the camera's own /etc/waybeam.json once after every new image (fw#19/#20: a copy kept on the flash
# from an older image hid audio/snapshot on, so the camera had no sound and no photo).
# Video through the WireGuard tunnel (owner's drone, 2026-12-10: «відео так і не з’явилось» with the WireGuard type):
# Waybeam's connected UDP socket keeps the source address its first connect() chose (the camera's LAN address) when
# the station points it at the tunnel live; the hub drops a packet whose source is not the camera's tunnel address.
# Unconnected (connectedUdp false), the kernel picks the source for every packet by its route. And a video packet
# fits the tunnel whole: payload 1360 + RTP 12 + UDP/IPv4 28 = 1400 ≤ wg0's MTU 1420, the agent's spare packet
# (+14) too; Waybeam's 1400 made every full packet two in the tunnel (a lost half = the packet lost).
mkdir -p "$T/usr/share/uhyliant"
python3 - "$T/etc/waybeam.json" "$T/usr/share/uhyliant/waybeam-image.conf" <<'PY'
import json, sys
path, enforced_path = sys.argv[1], sys.argv[2]
with open(path) as f:
    cfg = json.load(f)
want = {
    ("outgoing", "enabled"): False,
    ("outgoing", "server"): "",
    ("discovery", "enabled"): False,
    ("snapshot", "enabled"): True,
    ("snapshot", "quality"): 90,
    ("record", "enabled"): False,
    ("video0", "size"): "1280x720",
    ("video0", "fps"): 60,
    ("video0", "bitrate"): 4096,
    ("video0", "gopSize"): 30.0,
    ("video0", "resilience"): "uhyliant",
    ("video0", "qpDelta"): 0,
    ("system", "webPort"): 80,
    # Sound from the camera's microphone (owner, 2026-12-09: mandatory): Opus (≈24 kbit/s, waybeam/apply.py) in the
    # video's own stream to the station (audioPort 0: the same socket, address and port as the video, so IPv6,
    # WireGuard, firewalls and NAT behave exactly as for the video; the station tells it apart by RTP type 98).
    ("audio", "enabled"): True,
    ("audio", "codec"): "opus",
    ("audio", "sampleRate"): 48000,
    ("audio", "channels"): 1,
    ("audio", "mute"): False,
    # Waybeam's audio.volume is the microphone's digital gain (−60 + volume × 0,9 dB): its 80 = +12 dB put E3822A's
    # steady hiss at −19 dBFS and left no room for 12S motors (2.1.31, owner: «дуже фонить»). 67 = 0 dB; the station
    # takes the hiss out itself (camera_audio.NoiseCleaner: SigmaStar's VQE needs libAPC_LINUX.so, not in OpenIPC).
    ("audio", "volume"): 67,
    ("outgoing", "audioPort"): 0,
    ("outgoing", "connectedUdp"): False,
    ("outgoing", "maxPayloadSize"): 1360,
}
# Set by the station while it runs (the agent: address, quality buttons): kept as the camera has them. The address
# is forgotten at every power-on anyway (S01uhforget). Picture settings are not in `want` at all.
LIVE = {("outgoing", "enabled"), ("outgoing", "server"), ("video0", "size"), ("video0", "fps"), ("video0", "bitrate")}
missing = []
for (section, key), value in want.items():
    if key in cfg.get(section, {}):
        cfg[section][key] = value
    else:
        missing.append(f"{section}.{key}")
if missing:
    sys.exit("waybeam.json has no " + ", ".join(missing) + ": the pinned Waybeam changed, check the defaults")
with open(path, "w") as f:
    json.dump(cfg, f, indent=2)
    f.write("\n")
# One line per key: «.section.key <JSON value>», as json_cli -s takes them (strings in quotes).
with open(enforced_path, "w") as f:
    f.write("# Waybeam keys this image sets in /etc/waybeam.json after an update (S01uhforget); written by post-build.sh\n")
    for (section, key), value in want.items():
        if (section, key) not in LIVE:
            f.write(f".{section}.{key} {json.dumps(value)}\n")
PY
# The name the camera shows (owner, 2026-12-08: our firmware is «Uhiles»): NAME/PRETTY_NAME only. The marks the
# station reads stay as they were (BUILD_OPTION=uhyliant, UHYLIANT_VERSION): a camera on an older image keeps being
# recognised as ours and updated by «Оновити».
# VERSION is ours too: OpenIPC writes its own tree's `git describe` there («-gc81d41a-dirty» on 0.2.10).
sed -i -e 's/^NAME=.*/NAME=Uhiles/' \
	-e"s/^PRETTY_NAME=.*/PRETTY_NAME=\"Uhiles ${UHYLIANT_VERSION:-dev}\"/" \
	-e"s/^VERSION=.*/VERSION=${UHYLIANT_VERSION:-dev}/" "$T/usr/lib/os-release"
grep -q '^NAME=Uhiles$' "$T/usr/lib/os-release"
grep -q '^VERSION=' "$T/usr/lib/os-release" || echo "VERSION=${UHYLIANT_VERSION:-dev}" >>"$T/usr/lib/os-release"
# Two copies of the firmware (uhupgrade). /init asks it before the settings part is mounted: a mount formats what it
# cannot read, and with the loader's settings lost that part would lie over the second copy. And an older station's
# «sysupgrade --archive=…» goes to uhupgrade when the camera has two copies.
sed -i "/^[[:space:]]*grep -q 'nand' \/proc\/cmdline || ! flash_aliased || aliased=true\$/a\\
\\t\\t\$aliased || /usr/bin/uhupgrade guard || aliased=true" "$T/init"
grep -q '/usr/bin/uhupgrade guard || aliased=true$' "$T/init"
# (Not «exec»: that station takes a camera without a process named sysupgrade for one that wrote nothing.)
sed -i '1a grep -q "(kernel_alt)" /proc/cmdline \&\& { /usr/bin/uhupgrade sysupgrade "$@"; exit; }' "$T/usr/sbin/sysupgrade"
sed -n 2p "$T/usr/sbin/sysupgrade" | grep -q '{ /usr/bin/uhupgrade sysupgrade "$@"; exit; }$'
sh -n "$T/init" && sh -n "$T/usr/sbin/sysupgrade"
# Our version, written last: build.sh takes its presence as «this hook ran to the end».
echo "UHYLIANT_VERSION=${UHYLIANT_VERSION:-dev}" >>"$T/usr/lib/os-release"
