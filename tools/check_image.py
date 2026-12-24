"""Checks a built image and writes its manifest (out/<board>/manifest.json): sizes, SHA-256, what is inside.

Fails (exit 1) when the image breaks a rule the station or the camera relies on:
  - firmware.bin fits its slot (our board: one A/B copy of its flash, tools/boards.py; any board: the 16 MB chip), the
    kernel fits what U-Boot reads (2 MiB, the family's);
  - our board: the image is for the chip and the sensor the board says, a board not checked on hardware is never a release;
  - our board: os-release VERSION is ours; the Waybeam settings an update must apply (waybeam-image.conf);
    Waybeam, our agent, guard, forget, first boot, key-only SSH; no Majestic, ZeroTier, NTP, claim page,
    no password for root, no private key anywhere.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import boards  # noqa: E402

KIB = 1024
CHIP_FIRMWARE_KIB = 16 * 1024 - 320 - 256  # OpenIPC's split limit on 16 MB
KERNEL_READ_KIB = 2048

REQUIRED = [
    "usr/bin/waybeam",
    "usr/bin/json_cli",
    "etc/waybeam.json",
    "etc/init.d/S95waybeam",
    "usr/bin/uhagent",
    "usr/bin/uhguard",
    "usr/bin/uhkeys",
    "etc/init.d/S00uhfc",
    "etc/init.d/S94uhfc",
    "etc/init.d/S01uhforget",
    "etc/init.d/S02uhfirstboot",
    "etc/init.d/S99uhguard",
    "usr/bin/wg",
    "usr/bin/uhwg",
    "usr/bin/uhircut",
    "etc/init.d/S42uhwg",
    "usr/share/udhcpc/default.script.d/uhwg",
    "usr/share/udhcpc/default.script",
    "usr/share/uhyliant/meet-ca.pem",
    "usr/bin/curl",
    "etc/init.d/S60uhuvc",
    "usr/bin/uhusb",
    "usr/bin/uhuvchold",
    "usr/bin/uhlastlog",
    "usr/bin/uhplanned",
    "etc/init.d/S03uhlastboot",
    "etc/init.d/S04uhipv6",
    "usr/share/uhyliant/waybeam-image.conf",
    "usr/bin/uhssh",
    "etc/init.d/S51uhssh",
    "etc/init.d/S97uhagent",
    "etc/init.d/S38uhmac",
    "usr/bin/uhmac",
    "etc/init.d/S41uhnetwatch",
    "usr/bin/uhnetwatch",
    "etc/init.d/S50dropbear",
    "etc/init.d/S96uhwbwatch",
    "usr/bin/uhwbwatch",
    "etc/init.d/S98uhkeep",
    "usr/bin/uhkeep",
    "usr/bin/uhtime",
    "usr/share/uhyliant/uh.sh",
]
# What must also be executable (everything else in REQUIRED is read, not run).
PROGRAMS = ("usr/bin/", "etc/init.d/", "usr/share/udhcpc/default.script")
# Nothing that runs at boot or at a new address may ask the internet for the time and wait (audit 2.1.48, W2): uhtime
# does it in the background.
BOOT_SCRIPTS = ["usr/share/udhcpc/default.script", "usr/share/udhcpc/default.script.d/*", "etc/init.d/*",
                "etc/network/*/*", "etc/rc.local"]
ASKS_TIME = re.compile(r"\b(?:ntpd|ntpdate|rdate|sntp|chronyd)\b")
# Waybeam keys every image must set again after an update (S01uhforget, waybeam-image.conf), and the ones it must
# leave to the station (set live).
IMAGE_KEYS = [
    ".audio.enabled",
    ".audio.volume",  # 0 dB: the hiss and motors fit (2.1.31, «дуже фонить»)
    ".snapshot.enabled",
    ".video0.resilience",
    ".video0.qpDelta",
    ".discovery.enabled",
    ".outgoing.connectedUdp",
    ".outgoing.maxPayloadSize",
]
# A video packet whole inside the WireGuard tunnel (MTU 1420): payload + RTP 12 + UDP/IPv4 28, and the agent's spare
# packet 14 more (its header 12 + the packet's length 2).
TUNNEL_MTU = 1420
MAX_PAYLOAD = TUNNEL_MTU - 12 - 28 - 14
LIVE_KEYS = [".outgoing.enabled", ".outgoing.server", ".video0.size", ".video0.fps", ".video0.bitrate"]
# The last log across a reset (S03uhlastboot): pstore/ramoops and SigmaStar's reset reason, modules on the rootfs.
LASTBOOT_MODULES = ["fs/pstore/pstore.ko", "fs/pstore/ramoops.ko", "drivers/sstar/rebootstate/reboot_state.ko"]
FORBIDDEN = [
    "usr/bin/majestic",
    "etc/init.d/S95majestic",
    "var/www/setup.html",
    "usr/sbin/zerotier-one",
    "etc/init.d/S90zerotier",
    "etc/init.d/S49ntpd",
    "usr/sbin/openipc-claim",
    "etc/init.d/S98wireguard",
]
PRIVATE_KEY = re.compile(rb"-----BEGIN (?:OPENSSH |RSA |EC |DSA )?PRIVATE KEY-----")


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def uimage_size(firmware: bytes) -> int:
    magic, _, _, size = struct.unpack(">IIII", firmware[:16])
    if magic != 0x27051956:
        raise ValueError("firmware.bin does not start with a uImage")
    return 64 + size


def check_image_conf(target: Path, waybeam: dict) -> list[str]:
    """waybeam-image.conf: «.section.key <JSON>» lines S01uhforget writes into the camera's kept waybeam.json."""
    errors = []
    conf = {}
    for line in (target / "usr/share/uhyliant/waybeam-image.conf").read_text().splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        key, _, value = line.partition(" ")
        try:
            conf[key] = json.loads(value)
        except ValueError:
            errors.append(f"waybeam-image.conf: {key} has no JSON value")
            continue
        section, _, name = key.lstrip(".").partition(".")
        if waybeam.get(section, {}).get(name, object()) != conf[key]:
            errors.append(f"waybeam-image.conf: {key} differs from the image's waybeam.json")
    for key in IMAGE_KEYS:
        if key not in conf:
            errors.append(f"waybeam-image.conf must set {key} after an update")
    for key in LIVE_KEYS:
        if key in conf:
            errors.append(f"waybeam-image.conf must not set {key}: the station sets it live")
    return errors


def check_boot(target: Path) -> list[str]:
    errors = []
    for pattern in BOOT_SCRIPTS:
        for path in sorted(target.glob(pattern)):
            if not path.is_file():
                continue
            code = [x for x in path.read_text(errors="replace").splitlines() if not x.lstrip().startswith("#")]
            if any(ASKS_TIME.search(line) for line in code):
                errors.append(f"{path.relative_to(target).as_posix()} asks for internet time: the boot must not wait (uhtime)")
    if '>>"$LOG_PATH"' not in (target / "etc/init.d/S95waybeam").read_text():
        errors.append("S95waybeam must append to waybeam.log: uhwbwatch cuts it while it is written")
    return errors


def agent_check(binary: bytes, md5: str | None) -> list[str]:
    """The image's agent is the station's own build, byte for byte (owner 2026-12-15; drone check 2.1.24): its md5 is
    AGENT_MD5 of openipc.lock (tools/sync_agent.py). Hardened by the station's build: a static PIE (ET_DYN) with the
    stack protector (its CI runs it under qemu); a stripped static program has no symbol names left to look at here."""
    errors = []
    if binary[:4] != b"\x7fELF" or len(binary) < 18:
        return ["usr/bin/uhagent is not an ELF program"]
    e_type = struct.unpack_from("<H" if binary[5] == 1 else ">H", binary, 16)[0]
    if e_type != 3:
        errors.append("uhagent must be a PIE (the station's static-pie build): ET_DYN")
    if not md5:
        errors.append("openipc.lock has no AGENT_MD5 (tools/sync_agent.py)")
    elif hashlib.md5(binary).hexdigest() != md5:
        errors.append("usr/bin/uhagent is not the station's agent build (AGENT_MD5): something changed its bytes")
    return errors


def lock_values(path: Path) -> dict:
    """openipc.lock as {NAME: value}."""
    out = {}
    for line in path.read_text().splitlines():
        key, sep, value = line.partition("=")
        if sep and not key.startswith("#"):
            out[key.strip()] = value.strip()
    return out


def check_board(board: dict, out: Path, target: Path, release: dict, version: str | None) -> list[str]:
    """The image is really this board's: its chip, its sensor's driver, its values in our scripts, its state."""
    errors = []
    if version and board["STATE"] != "supported":
        errors.append(f"{board['BOARD']} is not checked on hardware: it must not become the release {version}")
    if (release.get("UHYLIANT_BOARD_STATE", "supported")) != board["STATE"]:
        errors.append(f"os-release must say UHYLIANT_BOARD_STATE={board['STATE']} (none = supported)")
    if release.get("BUILD_PLATFORM") != f"{board['SOC']}_uhyliant":
        errors.append(f"os-release BUILD_PLATFORM must be {board['SOC']}_uhyliant: the image is for another chip")
    packages = [p.name for p in out.glob("*.tgz")]
    if not packages or any(not name.startswith(f"uhiles.{board['SOC']}-nor-split.") for name in packages):
        errors.append(f"the package must be named uhiles.{board['SOC']}-nor-split…tgz: {packages}")
    if any("NOT-CHECKED" in name for name in packages) != (board["STATE"] != "supported"):
        errors.append("only the package of a board not checked on hardware says so in its name")
    if not list(target.glob(f"lib/modules/*/{board['family']['VENDOR']}/sensor_{board['SENSOR']}_mipi.ko")):
        errors.append(f"missing the driver of the board's sensor (sensor_{board['SENSOR']}_mipi.ko)")
    for rel in boards.RENDERED:
        if (target / rel).exists() and boards.MARK.search((target / rel).read_text(errors="replace")):
            errors.append(f"{rel} still has a @MARK@ in place of the board's value (tools/boards.py render)")
    return errors


def check(
    board: str, out: Path, target: Path | None, agent_md5: str | None = None, version: str | None = None
) -> tuple[dict, list[str]]:
    errors = []
    firmware = (out / "firmware.bin").read_bytes()
    kernel = uimage_size(firmware)
    info = {
        "board": board,
        "firmware_bin": {"size": len(firmware), "sha256": hashlib.sha256(firmware).hexdigest()},
        "kernel_size": kernel,
        "rootfs_size": len(firmware) - kernel,
        "packages": {p.name: {"size": p.stat().st_size, "sha256": sha256(p)} for p in sorted(out.glob("*.tgz"))},
    }
    model = boards.load(board) if "uhyliant" in board else None
    if model:
        info.update(
            chip=model["SOC"],
            sensor=model["SENSOR"],
            family=model["FAMILY"],
            flash_mb=int(model["FLASH_MB"]),
            ram_mb=int(model["RAM_MB"]),
            state=model["STATE"],
        )
    limit = boards.SLOT_KIB[int(model["FLASH_MB"])] if model else CHIP_FIRMWARE_KIB
    kernel_read = int(model["family"]["KERNEL_READ_KIB"]) if model else KERNEL_READ_KIB
    without = model["WITHOUT"].split(",") if model else []
    if len(firmware) > limit * KIB:
        errors.append(f"firmware.bin {len(firmware) // KIB} KiB > {limit} KiB")
    if kernel > kernel_read * KIB:
        errors.append(f"kernel {kernel // KIB} KiB > {kernel_read} KiB")
    release = {}
    if (out / "os-release").exists():
        for line in (out / "os-release").read_text().splitlines():
            key, sep, value = line.partition("=")
            if sep:
                release[key] = value.strip('"')
    info["os_release"] = release
    if model and target is not None:
        errors += check_board(model, out, target, release, version)
        for rel in REQUIRED:
            if not (target / rel).exists():
                errors.append(f"missing {rel}")
            elif rel.startswith(PROGRAMS) and not (target / rel).stat().st_mode & 0o111:
                errors.append(f"not executable: {rel}")
        errors += check_boot(target)
        for rel in FORBIDDEN:
            if (target / rel).exists():
                errors.append(f"must not be in the image: {rel}")
        if release.get("BUILD_OPTION") != "uhyliant" or not release.get("UHYLIANT_VERSION"):
            errors.append("os-release has no BUILD_OPTION=uhyliant / UHYLIANT_VERSION")
        if version and release.get("UHYLIANT_VERSION") != version:
            errors.append(f"os-release UHYLIANT_VERSION must be {version} (the tag = the station's version)")
        if release.get("VERSION") != release.get("UHYLIANT_VERSION"):
            errors.append("os-release VERSION must be our version (UHYLIANT_VERSION), not OpenIPC's")
        if release.get("NAME") != "Uhiles" or not release.get("PRETTY_NAME", "").startswith("Uhiles "):
            errors.append("os-release must name the firmware Uhiles (NAME, PRETTY_NAME)")
        if not (target / "etc/openipc_banner").exists() or b"OpenIPC" not in (target / "etc/openipc_banner").read_bytes():
            errors.append("missing our login banner (/etc/openipc_banner)")
        if any(p.name.startswith("openipc.") for p in out.glob("*.tgz")):
            errors.append("packages must be named uhiles.<soc>-nor-split.tgz")
        shadow = (target / "etc/shadow").read_text().splitlines()
        root = next((line for line in shadow if line.startswith("root:")), "")
        if root.split(":")[1:2] != ["*"]:
            errors.append("root must have no password (shadow field '*')")
        dropbear = (target / "etc/init.d/S50dropbear").read_text()
        if not re.search(r'DAEMON_ARGS="[^"]*-s\b', dropbear) or re.search(r'DAEMON_ARGS="[^"]*-B\b', dropbear):
            errors.append("dropbear must run with -s (no password login) and without -B")
        waybeam = json.loads((target / "etc/waybeam.json").read_text())
        if waybeam.get("outgoing", {}).get("server") or waybeam.get("discovery", {}).get("enabled"):
            errors.append("waybeam.json must send nowhere and announce nothing by default")
        video0 = waybeam.get("video0", {})
        if video0.get("resilience") != "uhyliant" or video0.get("qpDelta") != 0:
            errors.append("waybeam.json must run intra refresh (resilience uhyliant, qpDelta 0): no 1 Hz stutter")
        outgoing = waybeam.get("outgoing", {})
        if outgoing.get("connectedUdp") is not False:
            errors.append(
                "waybeam.json must send unconnected (outgoing.connectedUdp false): a connected socket keeps the LAN"
                " source address when the station points the video at the WireGuard tunnel, and the hub drops it"
            )
        payload = outgoing.get("maxPayloadSize")
        if not isinstance(payload, int) or not 576 <= payload <= MAX_PAYLOAD:
            errors.append(f"waybeam.json outgoing.maxPayloadSize must be 576..{MAX_PAYLOAD}: whole inside the tunnel")
        errors += check_image_conf(target, waybeam)
        # Low bitrates (owner, 2026-12-09: «0,5 Мбіт/с» sent 1.0-1.2): Waybeam's floor lowered, and published for the agent.
        floor = target / "usr/share/uhyliant/venc-min-kbps"
        text = floor.read_text().strip() if floor.exists() else ""
        if not text.isdigit() or not 64 <= int(text) < 1000:
            errors.append("usr/share/uhyliant/venc-min-kbps must give Waybeam's lowered bitrate floor (64..999 kbit/s)")
        for path in target.rglob("*"):
            if path.is_file() and not path.is_symlink() and path.stat().st_size < 64 * KIB:
                if PRIVATE_KEY.search(path.read_bytes()):
                    errors.append(f"private key in the image: {path.relative_to(target)}")
        # Picture-in-picture: the USB camera driver (modules on the rootfs) and our part in Waybeam.
        if not list(target.glob("lib/modules/*/kernel/drivers/media/usb/uvc/uvcvideo.ko")):
            errors.append("missing uvcvideo.ko (USB cameras for the picture-in-picture)")
        for rel in LASTBOOT_MODULES:
            if not list(target.glob(f"lib/modules/*/kernel/{rel}")):
                errors.append(f"missing {rel.rsplit('/', 1)[1]} (the last log across a reset)")
        # IPv6 (owner, 2026-12-08): a module on the rootfs, and Waybeam sends to an IPv6 address.
        if not list(target.glob("lib/modules/*/kernel/net/ipv6/ipv6.ko")):
            errors.append("missing ipv6.ko (IPv6)")
        waybeam_bin = (target / "usr/bin/waybeam").read_bytes()
        if b"/tmp/uhvenc-floor" not in waybeam_bin:
            errors.append("waybeam lacks our bitrate floor (uh_venc_floor.h)")
        if "camera2" not in without and b"/api/v1/pip" not in waybeam_bin:
            errors.append("waybeam has no USB video stream (/api/v1/pip)")
        if "zone" not in without and b"/api/v1/zone" not in waybeam_bin:
            errors.append("waybeam has no zone window (/api/v1/zone)")
        if b"/api/v1/flicker" not in waybeam_bin:
            errors.append("waybeam has no anti-flicker (/api/v1/flicker)")
        if b"/api/v1/picture" not in waybeam_bin:
            errors.append("waybeam has no picture settings (/api/v1/picture)")
        if "camera2" not in without and b"/api/v1/usbctl" not in waybeam_bin:
            errors.append("waybeam has no camera 2 picture settings (/api/v1/usbctl)")
        if b"invalid IP address" not in waybeam_bin:
            errors.append("waybeam cannot send to an IPv6 address (waybeam-ipv6.patch)")
        if b"uhyliant" not in waybeam_bin:
            errors.append("waybeam has no resilience preset «uhyliant» (intra refresh)")
        dropbear_listen = (target / "usr/bin/uhssh").read_text() if (target / "usr/bin/uhssh").exists() else ""
        if "uhssh" not in dropbear or "-p 22 " in dropbear.split("DAEMON_ARGS=", 1)[-1].split("\n", 1)[0] + " ":
            errors.append("dropbear must listen only where uhssh says (the cable LAN, the tunnel), not on every address")
        if "wlan" in re.sub(r"#.*", "", dropbear_listen).replace("never wlan", ""):
            errors.append("uhssh must never listen on Wi-Fi")
        agent = (target / "usr/bin/uhagent").read_bytes()
        info["agent_md5"] = hashlib.md5(agent).hexdigest()  # the station's firmware_pin «agent_md5»
        errors += agent_check(agent, agent_md5)
        info["developer_keys"] = sorted(p.name for p in (target / "usr/share/uhyliant/keys").glob("*.pub"))
    return info, errors


def main(argv=None) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--board", required=True)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--target", type=Path)
    parser.add_argument("--version", help="the UHYLIANT_VERSION a tagged build must carry")
    parser.add_argument("--lock", type=Path, default=Path(__file__).resolve().parent.parent / "openipc.lock")
    args = parser.parse_args(argv)
    md5 = lock_values(args.lock).get("AGENT_MD5")
    info, errors = check(args.board, args.out, args.target, agent_md5=md5, version=args.version)
    (args.out / "manifest.json").write_text(json.dumps(info, indent=2) + "\n")
    print(json.dumps({k: info[k] for k in ("board", "firmware_bin", "kernel_size", "rootfs_size")}, indent=2))
    for error in errors:
        print(f"ERROR: {error}", file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
