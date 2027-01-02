"""A simulated camera for the tests of two firmware copies (uhupgrade).

What is real: uhupgrade itself (under busybox, the camera's shell), U-Boot v2015.01 with the camera's memory map and
flash size (tools/uboot_sandbox: the same command interpreter, cmp, mw, sf and bootm as in the camera), the bytes on
the chip. What is a model, written from the sources: how the kernel divides the flash (openipc/linux split_layout.c and
cmdlinepart.c), what OpenIPC's /init does with the settings part (general/overlay/init), jffs2 (one archive in the
first blocks of its part; a mount erases every other block that is not blank, as jffs2's scan does).

The chip is a file. Every erase and every program of a block is noted, so a test can stop the power at any of them.
Files of the settings part are changed by the real scripts (S01uhforget, uhupgrade); file_cut.c stops the power there.
"""

from __future__ import annotations

import hashlib
import io
import json
import operator
import os
import random
import re
import shutil
import struct
import subprocess
import tarfile
import zlib
from dataclasses import dataclass
from functools import cache, cached_property, reduce
from pathlib import Path

HERE = Path(__file__).resolve().parent
OVERLAY = HERE.parent.parent / "uhyliant/package/uhyliant-base/overlay"
TOOL = OVERLAY / "usr/bin/uhupgrade"
UH_SH = OVERLAY / "usr/share/uhyliant/uh.sh"
# Scripts of the image that change files of the settings part because another image runs now, in the start's order.
START_SCRIPTS = ["etc/init.d/S01uhforget"]
BLOCK = 0x10000
CHIP = 0x1000000
ENV, A_KERNEL, A_ROOTFS, B_KERNEL, B_ROOTFS = 0x40000, 0x50000, 0x250000, 0x750000, 0x950000
KERNEL_SIZE, ROOTFS_SIZE = 0x200000, 0x500000
DATA, COPY, GOOD, TRIES = 0xE50000, 0xFD0000, 0xFE0000, 0xFF0000
REGIONS = [
    (0, ENV, "завантажувач"),
    (ENV, A_KERNEL, "налаштування завантажувача"),
    (A_KERNEL, A_ROOTFS, "ядро A"),
    (A_ROOTFS, B_KERNEL, "система A"),
    (B_KERNEL, B_ROOTFS, "ядро B"),
    (B_ROOTFS, DATA, "система B"),
    (DATA, COPY, "налаштування камери"),
    (COPY, GOOD, "копія налаштувань завантажувача"),
    (GOOD, TRIES, "запис «справна»"),
    (TRIES, CHIP, "запис спроб"),
]
# What the loader may read: the test's cache of its starts stands on these alone (checked at every real start).
LOADER_READS = [
    (ENV, BLOCK),
    (A_KERNEL, KERNEL_SIZE),
    (B_KERNEL, KERNEL_SIZE),
    (COPY, 0x100),
    (GOOD, BLOCK),
    (TRIES, BLOCK),
]
# The environment of an OpenIPC camera on this chip (the owner's camera without its own numbers).
STOCK_ENV = {
    "baudrate": "115200",
    "baseaddr": "0x21000000",
    "bootargs": "console=ttyS0,115200 panic=20 root=/dev/mtdblock3 init=/init mtdparts=NOR_FLASH:256k(boot),64k(env),"
    "-(firmware) LX_MEM=${memlx} mma_heap=mma_heap_name0,miu=0,sz=${memsz} cma=2M",
    "bootcmd": "sf probe 0; setenv setargs setenv bootargs ${bootargs}; run setargs; sf read ${baseaddr} ${kernaddr} "
    "${kernsize}; bootm ${baseaddr}",
    "bootdelay": "0",
    "ethaddr": "02:00:00:00:00:01",
    "kernaddr": "0x50000",
    "kernsize": "0x200000",
    "sensor": "imx335",
    "soc": "ssc30kq",
}


@cache
def packed_tool() -> bytes:
    """uhupgrade as the package carries it (build.sh): one file, for a camera whose image has no uh.sh."""
    return subprocess.run(["sh", HERE.parent / "one_file.sh", TOOL, UH_SH], check=True, capture_output=True).stdout


def region(at: int) -> str:
    return next(name for start, end, name in REGIONS if start <= at < end)


def round_up(size: int) -> int:
    return (size + BLOCK - 1) // BLOCK * BLOCK


def pad(data: bytes, size: int, fill: bytes = b"\0") -> bytes:
    return data + fill * (size - len(data))


def make_env(values: dict) -> bytes:
    body = pad(b"\0".join(f"{k}={v}".encode() for k, v in values.items()) + b"\0\0", BLOCK - 4)
    return struct.pack("<I", zlib.crc32(body)) + body


def read_env(data: bytes) -> dict | None:
    if struct.unpack("<I", data[:4])[0] != zlib.crc32(data[4:BLOCK]):
        return None
    lines = data[4 : data.index(b"\0\0", 4)].split(b"\0")
    return dict(line.decode().split("=", 1) for line in lines)


@dataclass(frozen=True)
class Image:
    """One firmware: its kernel, its root file system, and whether it knows two copies (kernel patch, guard, watch)."""

    version: str
    kernel: bytes
    rootfs: bytes
    knows: bool = True

    @classmethod
    def make(cls, version: str, *, knows: bool = True, kernel: int = 2_057_560, rootfs: int = 5_059_864) -> Image:
        """Sizes of Uhiles 2.1.48 unless given."""
        noise = random.Random(version)
        body = noise.randbytes(kernel - 64)
        head = struct.pack(
            ">7I4B32s", 0x27051956, 0, 0, len(body), 0x20008000, 0x20008000, zlib.crc32(body), 5, 2, 2, 0, b"Linux-4.9.84-ssc30kq"
        )
        head = head[:4] + struct.pack(">I", zlib.crc32(head)) + head[8:]
        squash = b"hsqs" + bytes(36) + struct.pack("<Q", rootfs) + noise.randbytes(rootfs - 48)
        return cls(version, head + body, squash, knows)

    @cached_property
    def crc(self) -> str:
        return self.kernel[24:28].hex()

    @property
    def firmware(self) -> bytes:
        return pad(self.kernel, round_up(len(self.kernel))) + pad(self.rootfs, round_up(len(self.rootfs)))

    def package(
        self,
        path: Path,
        *,
        knows: bool | None = None,
        md5: str | None = None,
        soc: str = "ssc30kq",
        platform: str = "ssc30kq_uhyliant",
    ) -> Path:
        name = f"firmware.bin.{soc}"
        files = {name: self.firmware}
        files[name + ".md5sum"] = f"{md5 or hashlib.md5(self.firmware).hexdigest()}  {name}\n".encode()
        if self.knows if knows is None else knows:
            files["uhupgrade"] = packed_tool()
            files["uhversion"] = (self.version + "\n").encode()
            files["uhplatform"] = (platform + "\n").encode()
        with tarfile.open(path, "w:gz", compresslevel=1) as tar:
            for member, data in files.items():
                info = tarfile.TarInfo(member)
                info.size, info.mode = len(data), 0o755
                tar.addfile(info, io.BytesIO(data))
        return path


def msp_status(armed: bool) -> bytes:
    """A flight controller's answer to MSP_STATUS: the ARM box is the first bit of the flags."""
    body = bytes([11, 101]) + struct.pack("<HHHIB", 125, 0, 33, 0x40 | armed, 0)
    return b"$M>" + body + bytes([reduce(operator.xor, body)])


def heartbeat(armed: bool, autopilot: int = 3, v2: bool = True) -> bytes:
    """MAVLink's HEARTBEAT (id 0) of a vehicle, or of something else on the same wire (autopilot 8)."""
    payload = struct.pack("<IBBBBB", 0, 2, autopilot, 0x51 | armed << 7, 4, 3)
    head = bytes([9, 0, 0, 7, 1, 1, 0, 0, 0]) if v2 else bytes([9, 7, 1, 1, 0])
    crc = 0xFFFF
    for byte in head + payload + bytes([50]):
        byte ^= crc & 0xFF
        byte = (byte ^ byte << 4) & 0xFF
        crc = (crc >> 8 ^ byte << 8 ^ byte << 3 ^ byte >> 4) & 0xFFFF
    return (b"\xfd" if v2 else b"\xfe") + head + payload + struct.pack("<H", crc)


FS_MAGIC = b"\x85\x19MODELFS"
BLOB_MAGIC = b"OPENIPC-OVL1"


def pack_fs(settings: dict) -> bytes:
    data = json.dumps(settings, sort_keys=True).encode()
    head = FS_MAGIC + struct.pack("<I", len(data)) + hashlib.sha256(data).digest()
    return pad(head + data, round_up(len(head) + len(data)), b"\xff")


def unpack_fs(data: bytes) -> dict | None:
    if not data.startswith(FS_MAGIC):
        return None
    at = len(FS_MAGIC)
    size = struct.unpack_from("<I", data, at)[0]
    body = data[at + 36 : at + 36 + size]
    return json.loads(body) if hashlib.sha256(body).digest() == data[at + 4 : at + 36] else None


class Loader:
    """U-Boot, and the memory of its earlier starts: the same bytes give the same start."""

    def __init__(self, binary: Path, cache: Path):
        self.binary, self.cache = binary, cache
        cache.mkdir(parents=True, exist_ok=True)

    def start(self, chip: Path) -> dict:
        """{"crc", "args"} of the kernel it starts (None: a reset), "writes": [(offset, bytes or None = erase)]."""
        with chip.open("rb") as file:
            digest = hashlib.sha1()
            for at, size in LOADER_READS:
                file.seek(at)
                digest.update(file.read(size))
        kept = self.cache / digest.hexdigest()
        if kept.exists():
            result = json.loads(kept.read_text())
            with chip.open("r+b") as file:
                for at, data in result["writes"]:
                    file.seek(at)
                    old = b"" if data is None else file.read(len(data) // 2)
                    file.seek(at)
                    file.write(b"\xff" * BLOCK if data is None else bytes(a & b for a, b in zip(old, bytes.fromhex(data))))
        else:
            result = self.run(chip)
            fresh = kept.with_suffix(f".{os.getpid()}")
            fresh.write_text(json.dumps(result))
            fresh.replace(kept)
        result["writes"] = [(at, None if data is None else bytes.fromhex(data)) for at, data in result["writes"]]
        return result

    @staticmethod
    def replay(before: bytes, writes: list) -> bytes:
        chip = bytearray(before)
        for at, data in writes:
            new = b"\xff" * BLOCK if data is None else bytes.fromhex(data)
            old = chip[at : at + len(new)]
            chip[at : at + len(new)] = new if data is None else bytes(a & b for a, b in zip(old, new))
        return bytes(chip)

    def run(self, chip: Path) -> dict:
        before = chip.read_bytes()
        command = [self.binary, "--spi_sf", f"0:0:UHNOR128:{chip}", "-d", self.binary.with_name("u-boot.dtb")]
        done = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
        text = re.sub(r"\x1b\[[\d;]*m|\r", "", done.stdout.decode("latin-1"))
        writes = []
        for line in re.findall(r"UH-NOR (.*)$", text, re.M):  # may follow the loader's own words on the line
            op, at, size, *data = line.split()
            at, size = int(at, 16), int(size, 16)
            if op == "R":
                if not any(start <= at and at + size <= start + length for start, length in LOADER_READS):
                    raise AssertionError(f"the loader read 0x{at:x}+0x{size:x}: not in LOADER_READS")
            elif op == "P" and at % BLOCK and writes and writes[-1][1] and at == writes[-1][0] + len(writes[-1][1]) // 2:
                writes[-1] = (writes[-1][0], writes[-1][1] + data[0])  # page after page of one block
            else:
                writes.append((at, data[0] if op == "P" else None))
        linux = re.search(r"^UH-LINUX (\w+) (.*?)\s*$", text, re.M)
        if self.replay(before, writes) != chip.read_bytes():
            raise AssertionError("the loader changed the chip in a way its journal does not say")
        if not linux and "UH-RESET" not in text:  # nothing to start: a camera resets, or waits at the prompt
            raise AssertionError("the loader neither started a kernel nor reset:\n" + text[-3000:])
        return {"crc": linux and linux[1], "args": linux and linux[2], "writes": writes}


STANDINS = {
    "logger": 'echo "logger $*" >>"$UHC/calls"\n',
    "uhplanned": 'echo "planned $*" >>"$UHC/calls"\n',
    "sync": "",
    # Waybeam's json_cli as it is: the file itself is emptied, then written. One key a line here (WAYBEAM below).
    "json_cli": 'if [ "$1" = -g ]; then tail -n 1 "$4" 2>/dev/null | grep -q "^}" && grep -q "^\\"$2\\": " "$4"; exit; fi\n'
    'tail -n 1 "$5" 2>/dev/null | grep -q "^}" || exit 1\n'
    'sed "s|^\\"$2\\": .*|\\"$2\\": $3,|" "$5" >"$UHC/json" && cat "$UHC/json" >"$5"\n',
    "umount": "",
    "pidof": '[ -f "$UHC/run_$1" ] && echo 1\n',
    # A restart ends the program that asked for it.
    "reboot": 'echo reboot >>"$UHC/events"\nkill -9 $PPID $(cat "$UHU_ROOT/tmp/uhupgrade.lock/pid" 2>/dev/null)\n',
    # Waiting costs nothing here: the camera's clock goes on by itself, and a test may change something meanwhile.
    "sleep": 'up=$(cut -d. -f1 "$UHU_ROOT/proc/uptime"); echo "$((up + ${UHC_SLEEP:-$1})).00 1" >"$UHU_ROOT/proc/uptime"\n'
    '[ ! -f "$UHC/on_sleep" ] || . "$UHC/on_sleep"\n',
    "mount": 'case "$*" in\n*remount,ro*) [ ! -f "$UHC/busy" ] && sed -i "s/ jffs2 rw/ jffs2 ro/" "$UHU_ROOT/proc/mounts" ;;\n'
    '*remount,rw*) sed -i "s/ jffs2 ro/ jffs2 rw/" "$UHU_ROOT/proc/mounts" ;;\nesac\n',
    "chroot": 'shift 2\nexec "$UHC_BUSYBOX" sh "$@"\n',
    # The camera's busybox is built without «z» in its tar (seen on E3822A, 2026-12-23): gunzip does that part.
    "tar": 'case "$1" in *z*) echo "tar: invalid option -- z" >&2; exit 1 ;; esac\nexec "$UHC_BUSYBOX" tar "$@"\n',
}


WAYBEAM = '{\n".outgoing.enabled": false,\n".outgoing.server": "",\n".video0.bitrate": 4096,\n".video0.size": "1280x720",\n".audio.volume": 67,\n"end": 0\n}\n'
KEYS = "etc/uhyliant/station_keys"  # without them no station is heard


def video_starts(settings: dict) -> bool:
    """Waybeam starts without a file, never with an empty or a cut one (audit of 2.1.48, W1)."""
    try:
        json.loads(settings.get("etc/waybeam.json", "{}"))
    except ValueError:
        return False
    return True


class Camera:
    """One chip and the root of the system that runs on it."""

    def __init__(self, where: Path, loader: Loader, busybox: Path, dd: Path, images: list[Image]):
        self.where, self.loader, self.busybox = where, loader, busybox
        self.images = {image.crc: image for image in images}
        self.root, self.chip, self.journal = where / "root", where / "chip", where / "journal"
        self.bin = where / "bin"
        self.bin.mkdir(parents=True)
        for name, text in STANDINS.items():
            path = self.bin / name
            path.write_text("#!/bin/sh\n" + text)
            path.chmod(0o755)
        shutil.copy(dd, self.bin / "dd")
        self.env = {
            "PATH": f"{self.bin}:{busybox.parent}",
            "UHU_ROOT": str(self.root),
            "UHU_GUARD_WORK": str(where / "guard"),
            "UHU_SLEEP": str(self.bin / "sleep"),
            "UHC": str(where),
            "UHC_CHIP": str(self.chip),
            "UHC_JOURNAL": str(self.journal),
            "UHC_DD": str(busybox.parent / "dd"),
            "UHC_BUSYBOX": str(busybox),
            "UH_ROOT": str(self.root),
            "UH_LIB": str(UH_SH),
        }
        self.sent = where / "uhupgrade"  # what a station puts on a camera whose image has no uhupgrade: no uh.sh there
        self.sent.write_bytes(packed_tool())
        self.count = where / "count"
        self.args, self.image, self.parts, self.saved = "", None, [], False
        self.station = True  # a station is there, with its signed requests
        # The flight controller found at the start (uhagent --scan-fc) and what its port gives: here it is not armed.
        self.protocol, self.wire = "MSP", msp_status(False)
        self.count_files: Path | None = None  # file_cut.so: count the changes of the settings' files
        self.cut: int | None = None  # … and stop the power at this one

    # ---- the chip

    def read(self, at: int, size: int) -> bytes:
        with self.chip.open("rb") as file:
            file.seek(at)
            return file.read(size)

    def write(self, at: int, data: bytes) -> None:
        with self.chip.open("r+b") as file:
            file.seek(at)
            file.write(data)

    def one_copy(self, image: Image, settings: dict, env: dict | None = None) -> None:
        """A camera as sysupgrade leaves it: one image behind the loader, the settings behind the image."""
        chip = bytearray(b"\xff" * CHIP)
        chip[:ENV] = random.Random("loader").randbytes(ENV)
        chip[ENV:A_KERNEL] = make_env(env or STOCK_ENV)
        firmware = image.firmware
        chip[A_KERNEL : A_KERNEL + len(firmware)] = firmware
        fs = pack_fs(settings)
        chip[A_KERNEL + len(firmware) : A_KERNEL + len(firmware) + len(fs)] = fs
        self.chip.write_bytes(chip)

    def operations(self) -> list[tuple[int, bytes | None]]:
        """The writes since the last call: (offset, bytes; None = erase of a block)."""
        out = []
        if self.journal.exists():
            with self.journal.open("rb") as file:
                while line := file.readline():
                    op, at, *size = line.split()
                    out.append((int(at), None if op == b"E" else file.read(int(size[0]))))
            self.journal.unlink()
        return out

    # ---- a start

    def split(self) -> list[tuple[str, int, int]] | None:
        """openipc/linux split_layout.c, split_find() and the table it registers."""
        head = self.read(A_KERNEL, 64)
        magic, _, _, size = struct.unpack(">4I", head[:16])
        if magic != 0x27051956 or not size:
            return None
        rootfs = round_up(A_KERNEL + 64 + size)
        if rootfs + BLOCK > CHIP:
            return None
        squash = self.read(rootfs, 48)
        used = struct.unpack("<Q", squash[40:])[0]
        if squash[:4] != b"hsqs" or not 0 < used <= CHIP - rootfs:
            return None
        data = round_up(rootfs + used)
        parts = [("boot", 0, ENV), ("env", ENV, BLOCK), ("firmware", A_KERNEL, CHIP - A_KERNEL)]
        parts += [("kernel", A_KERNEL, rootfs - A_KERNEL), ("rootfs", rootfs, data - rootfs)]
        return parts + ([("rootfs_data", data, CHIP - data)] if data < CHIP else [])

    @staticmethod
    def command_line(args: str) -> list[tuple[str, int, int]]:
        """drivers/mtd/cmdlinepart.c: «size[@offset](name)», the next part follows the one before it."""
        table = re.search(r"\bmtdparts=NOR_FLASH:(\S+)", args)
        parts, at = [], 0
        for size, offset, name in re.findall(r"(-|\d+k)(?:@(\d+)k)?\((\w+)\)", table[1] if table else ""):
            at = int(offset) * 1024 if offset else at
            length = min(CHIP - at, CHIP if size == "-" else int(size[:-1]) * 1024)
            parts.append((name, at, length))
            at += length
        return parts

    def set_system(self) -> None:
        """The files the tool reads: partitions, command line, version."""
        shutil.rmtree(self.root, ignore_errors=True)
        folders = ("proc", "dev", "tmp", "usr/lib", "usr/share/uhyliant", "sys/class/mtd", "overlay/root/etc", "rom/bin", "rom/etc")
        for sub in folders:
            (self.root / sub).mkdir(parents=True)
        (self.root / "rom/etc/waybeam.json").write_text(WAYBEAM)
        if self.image.knows:
            (self.root / "rom/usr/bin").mkdir(parents=True)
            shutil.copy(TOOL, self.root / "rom/usr/bin/uhupgrade")
        (self.root / "etc").symlink_to("overlay/root/etc")
        (self.root / "usr/share/uhyliant/waybeam-image.conf").write_text("# keys\n.audio.volume 67\n.outgoing.server \"\"\n")
        (self.root / "dev/zero").symlink_to("/dev/zero")
        rows = ["dev:    size   erasesize  name"]
        for n, (name, at, size) in enumerate(self.parts):
            rows.append(f'mtd{n}: {size:08x} 00010000 "{name}"')
            (self.root / f"sys/class/mtd/mtd{n}").mkdir()
            (self.root / f"sys/class/mtd/mtd{n}/offset").write_text(f"{at}\n")
            (self.root / f"sys/class/mtd/mtd{n}/size").write_text(f"{size}\n")
        (self.root / "proc/mtd").write_text("\n".join(rows) + "\n")
        (self.root / "proc/cmdline").write_text(self.args + "\n")
        (self.root / "proc/uptime").write_text("5.00 1\n")
        (self.root / "usr/lib/os-release").write_text(
            f"BUILD_PLATFORM=ssc30kq_uhyliant\nUHYLIANT_VERSION={self.image.version}\n"
        )
        self.settings_live = self.root / "overlay/root"
        self.count.unlink(missing_ok=True)
        self.mounts("rw")

    def mounts(self, how: str) -> None:
        kind = "jffs2" if self.saved else "tmpfs"
        (self.root / "proc/mounts").write_text(
            f"/dev/root {self.root}/rom squashfs ro 0 0\n/dev/mtdblock5 {self.root}/overlay {kind} {how},relatime 0 0\n"
        )

    def power_on(self) -> str:
        """One start: «up», or why it ended: «reset» (no kernel), «panic» (no root), «again» (uhupgrade restarted it)."""
        for leftover in ("events", "calls"):
            (self.where / leftover).unlink(missing_ok=True)
        self.image, self.saved, self.mounted = None, False, []
        started = self.loader.start(self.chip)
        self.loader_writes = started["writes"]
        if not started["crc"]:
            return "reset"
        self.args = started["args"]
        self.image = self.images[started["crc"]]
        parts = None if self.image.knows and "(kernel_alt)" in self.args else self.split()
        self.parts = parts or self.command_line(self.args)
        names = {name: (at, size) for name, at, size in self.parts}
        if not parts and len(self.parts) < 4:
            return "panic"  # no root file system behind the kernel: /dev/mtdblock3 is not there
        root = names["rootfs"] if parts else self.parts[3][1:]
        if self.read(root[0], len(self.image.rootfs)) != self.image.rootfs:
            return "panic"
        self.set_system()
        keep_off = False
        if self.image.knows:
            keep_off = self.tool("guard") != 0
            if self.events():
                return "again"
        data = names.get("rootfs_data")
        settings = {} if keep_off or not data else self.mount(*data)
        self.saved = not keep_off and bool(data)
        self.mounts("rw")
        for name, text in settings.items():
            path = self.settings_live / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        (self.settings_live / "etc/uhyliant").mkdir(parents=True, exist_ok=True)
        if not (self.settings_live / "etc/waybeam.json").exists():
            (self.settings_live / "etc/waybeam.json").write_text(WAYBEAM)  # the image's own shows through
        self.run_services()
        return "up"

    def mount(self, at: int, size: int) -> dict:
        """OpenIPC's overlay_carry_in(), then jffs2: settings found, everything else in the part blank."""
        raw = self.read(at, size)
        settings, carried = None, raw.startswith(BLOB_MAGIC)
        if carried and raw[12:24].isdigit():
            length = int(raw[12:24])
            try:
                with tarfile.open(fileobj=io.BytesIO(raw[24 : 24 + length])) as tar:
                    members = {m.name.removeprefix("./"): tar.extractfile(m).read().decode() for m in tar if m.isfile()}
                settings = {name.removeprefix("root/"): text for name, text in members.items()}
            except (tarfile.TarError, EOFError, zlib.error, OSError):
                settings = None
        if settings is None:
            settings = unpack_fs(raw)
        fs = pack_fs(settings or {})
        if carried:  # flash_eraseall of the whole part, then the archive unpacked into it
            blank = b"\xff" * BLOCK
            self.mounted = [(at + n, None) for n in range(0, size, BLOCK) if raw[n : n + BLOCK] != blank]
            self.mounted += [(at + n, fs[n : n + BLOCK]) for n in range(0, len(fs), BLOCK)]
        self.write(at, pad(fs, size, b"\xff"))
        return settings or {}

    def store(self) -> None:
        """The files as they are now, on the flash."""
        if self.saved:
            at, size = next((at, size) for part, at, size in self.parts if part == "rootfs_data")
            self.write(at, pad(pack_fs(self.settings()), size, b"\xff"))

    def run_services(self) -> None:
        """Our start scripts that touch the settings, then the video and the station's agent. The drone is not armed."""
        for script in START_SCRIPTS:
            self.run([self.busybox, "sh", OVERLAY / script, "start"], self.env)
        self.store()
        tmp = self.root / "tmp"
        settings = self.settings()
        if video_starts(settings):
            (tmp / "uhboot").write_text("firstframe=12\n")
        (self.where / "run_uhagent").touch()
        self.controller(self.protocol, self.wire)
        if self.station and KEYS in settings:
            (tmp / "uhagent.heard").write_text("at=5\n")
            for name in ("uh_station", "uh_station.0123456789abcdef"):  # camera_guard.py: its own note and the old single one
                (tmp / name).write_text("at=5\narmed=0\nstation=192.0.2.1\nid=0123456789abcdef\n")

    def controller(self, protocol: str, wire: bytes = b"", late: bool = False) -> None:
        """S00uhfc's result and the port («» = no controller): a file, so what it holds is there at every look.
        late = the saved controller was silent at the start and got its power afterwards, or never."""
        found = f"status=found\nport=/dev/ttyS3\nbaud=115200\nprotocol={protocol}\nvariant=BTFL\n"
        if late:
            found = f"status=none\nports=2\nwaiting=/dev/ttyS3 115200 {protocol} BTFL\n"
        (self.root / "tmp/uhfc.state").write_text(found if protocol else "status=none\nports=2\n")
        (self.root / "dev/ttyS3").write_bytes(wire)

    # ---- the running camera

    def run(self, command: list, env: dict) -> subprocess.CompletedProcess:
        if self.count_files:
            env = dict(env, LD_PRELOAD=str(self.count_files), UHC_CUT_COUNT=str(self.count))
            env["UHC_SETTINGS"] = str(self.settings_live.resolve())
            if self.cut:
                env["UHC_CUT"] = str(self.cut)
        return subprocess.run(command, env=env, cwd=self.where, capture_output=True, timeout=60)

    def tool(self, *args: str, sleep: int | None = None) -> int:
        env = dict(self.env, **({"UHC_SLEEP": str(sleep)} if sleep else {}))
        tool = TOOL
        if self.image and not self.image.knows:
            tool, env["UH_LIB"] = self.sent, "/none"
        done = self.run([self.busybox, "sh", tool, *map(str, args)], env)
        self.said = (done.stdout + done.stderr).decode()
        return done.returncode

    def watch(self) -> None:
        """The judge of the start, five minutes a look, until it is done or restarts the camera."""
        self.tool("watch", sleep=300)
        self.store()

    def events(self) -> list[str]:
        path = self.where / "events"
        return path.read_text().split() if path.exists() else []

    def status(self) -> dict:
        self.tool("status")
        return dict(line.split("=", 1) for line in self.said.splitlines() if "=" in line)

    def set(self, name: str, text: str) -> None:
        """A setting the camera's own programs change (on the flash as well)."""
        (self.settings_live / name).write_text(text)
        self.store()

    def settings(self) -> dict:
        files = (path for path in self.settings_live.rglob("*") if path.is_file())
        return {path.relative_to(self.settings_live).as_posix(): path.read_text() for path in files}

    def run_up(self, limit: int = 8) -> list[str]:
        """Starts until the camera stays up (its judge has nothing left to do), [] when it never does."""
        story = []
        for _ in range(limit):
            how = self.power_on()
            story.append(f"{how}:{self.image.version if self.image else '-'}")
            if how in ("reset", "panic") and not self.loader_writes:
                return []  # nothing changed: every next start is this one again
            if how != "up":
                continue
            if self.image.knows:
                self.watch()
            if not self.events():
                return story
        return []
