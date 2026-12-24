#!/usr/bin/env python3
"""The cameras Uhiles is built for: the common part, the chip family's part and the board's few lines, put together.

    uhyliant/configs/common.defconfig        the same for every camera
    uhyliant/families/<family>/              kernel, toolchain, patches, encoder driver (family.conf, defconfig, linux/)
    uhyliant/boards/<board>.conf             chip, sensor, flash, RAM, pins of one camera

    boards.py list                           every board and its state
    boards.py env <board>                    what build.sh needs, as shell assignments
    boards.py defconfig <board>              the board's Buildroot config
    boards.py render <board> <folder>        puts the board's values into @NAME@ marks of the files under <folder>
    boards.py matrix [supported|experimental|all]   the boards for CI, as JSON (default: only the supported ones)
    boards.py release <built> <folder>       the supported boards' files under their release names, with SHA256SUMS

A board is «supported» only after the checks on real hardware (the station's docs/ADD_CAMERA_UA.md). An «experimental»
one is built by hand only: never tagged, never released, never offered by the station. Everything is checked here before
an hour of building: a missing value, a pin that is not one, or a RAM layout in which the media heap fits nowhere.
"""

from __future__ import annotations

import hashlib
import json
import re
import shlex
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
STATES = ("supported", "experimental")
PARTS = ("zone", "camera2")  # parts of our Waybeam a board may go without (uhyliant/waybeam/apply.py)
OUR_WAYBEAM = "star6e"
AGENTS = ("armv7",)  # the agent builds the station makes (tools/sync_agent.py)
MIB = 1024 * 1024
RAMOOPS_SIZE = MIB
# What one copy of the firmware may take, KiB, by the flash size: the station's layout of that chip (nor_layout.py).
SLOT_KIB = {16: 7 * 1024}
# The camera Uhiles began with: its release files keep their names, every station and its pin knows them.
FIRST = "ssc30kq_uhyliant"
BOARD_KEYS = {
    "STATE", "FAMILY", "SOC", "SENSOR", "FLASH_MB", "RAM_MB", "IRCUT_PINS", "RAMOOPS_ADDR", "WITHOUT",
}
FAMILY_KEYS = {
    "VENDOR", "LINUX_COMMIT", "TOOLCHAIN_URL", "TOOLCHAIN_SHA256", "WAYBEAM", "AGENT", "KERNEL_READ_KIB", "POWER_REG",
    "WDT_REG", "RAM_BASE", "RAM_TOP_KEPT", "HEAP", "LOAD_BASE", "LOAD_SIZE",
}
MAY_BE_EMPTY = {"IRCUT_PINS", "RAMOOPS_ADDR", "WITHOUT", "POWER_REG", "WDT_REG"}
# The files with a board's or a family's value in them, and nothing else may keep a mark (check_image.py).
RENDERED = ("usr/bin/uhircut", "etc/init.d/S03uhlastboot")
MARK = re.compile(r"@(BOARD|IRCUT_PINS|POWER_REG|WDT_REG|RAMOOPS_ADDR|RAMOOPS_NODE)@")


class BoardError(Exception):
    """What is wrong with a board's or a family's lines."""


def read_conf(path: Path, keys: set[str]) -> dict[str, str]:
    """KEY=value lines; every key known, every known key there."""
    values = {}
    for line in path.read_text(encoding="utf8").splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        key, sep, value = line.partition("=")
        if not sep or key not in keys or key in values:
            raise BoardError(f"{path.name}: not expected: {line}")
        values[key] = value.strip()
    for key in sorted(keys):
        if key not in values or (not values[key] and key not in MAY_BE_EMPTY):
            raise BoardError(f"{path.name}: {key} is not given")
    return values


def names(root: Path = ROOT) -> list[str]:
    return sorted(p.stem for p in (root / "uhyliant/boards").glob("*.conf"))


def heap_size(family: dict[str, str], ram_mb: int) -> int:
    """The media heap this family's U-Boot asks for with this much RAM (bytes)."""
    sizes = dict(item.split(":") for item in family["HEAP"].split(","))
    if str(ram_mb) not in sizes:
        raise BoardError(f"no media heap known for {ram_mb} MiB of RAM: {family['HEAP']}")
    return int(sizes[str(ram_mb)], 0)


def check_ramoops(board: dict[str, str], family: dict[str, str]) -> None:
    """The kept 1 MiB leaves one whole piece of RAM above it for the media heap.

    The kernel takes the reserved memory out first and then looks for the heap from the top (arch/arm/mm/init.c,
    drivers/sstar/mma_heap/mdrv_mma_heap.c): found nowhere = it goes on without a heap, so without video."""
    if not board["RAMOOPS_ADDR"]:
        return
    at, ram, base = int(board["RAMOOPS_ADDR"], 0), int(board["RAM_MB"]) * MIB, int(family["RAM_BASE"], 0)
    top = base + ram - int(family["RAM_TOP_KEPT"], 0)
    heap = heap_size(family, int(board["RAM_MB"]))
    if at % MIB:
        raise BoardError(f"RAMOOPS_ADDR {at:#x} is not on a whole MiB")
    load = int(family["LOAD_BASE"], 0)
    if at < load + int(family["LOAD_SIZE"], 0) and at + RAMOOPS_SIZE > base:
        raise BoardError(f"RAMOOPS_ADDR {at:#x} is where the kernel runs or U-Boot loads a file")
    if top - (at + RAMOOPS_SIZE) < heap:
        raise BoardError(
            f"RAMOOPS_ADDR {at:#x}: {(top - at - RAMOOPS_SIZE) / MIB:.1f} MiB above it, the media heap needs"
            f" {heap / MIB:.1f} MiB: there would be no video"
        )


def load(name: str, root: Path = ROOT) -> dict:
    """{board: name, state, ..., family: {...}}, checked; BoardError says what is wrong."""
    path = root / "uhyliant/boards" / f"{name}.conf"
    if not path.is_file():
        raise BoardError(f"no such board: {name} (there are: {', '.join(names(root))})")
    board = read_conf(path, BOARD_KEYS)
    folder = root / "uhyliant/families" / board["FAMILY"]
    if not (folder / "family.conf").is_file():
        raise BoardError(f"{name}: Uhiles is not ported to the family {board['FAMILY']} yet (uhyliant/families/)")
    family = read_conf(folder / "family.conf", FAMILY_KEYS)
    if board["STATE"] not in STATES:
        raise BoardError(f"{name}: STATE is one of {', '.join(STATES)}")
    if name != f"{board['SOC']}_uhyliant" and name != f"{board['SOC']}_{board['SENSOR']}_uhyliant":
        raise BoardError(f"{name}: the name must be <chip>_uhyliant or <chip>_<sensor>_uhyliant")
    if not board["FLASH_MB"].isdigit() or int(board["FLASH_MB"]) not in SLOT_KIB:
        raise BoardError(f"{name}: the station has no layout for a flash of {board['FLASH_MB']} MB")
    pins = board["IRCUT_PINS"]
    if pins and (not re.fullmatch(r"\d{1,3},\d{1,3}", pins) or len(set(pins.split(","))) != 2):
        raise BoardError(f"{name}: IRCUT_PINS is two different GPIO numbers, or nothing when they are not known")
    if set(filter(None, board["WITHOUT"].split(","))) - set(PARTS):
        raise BoardError(f"{name}: WITHOUT is of {', '.join(PARTS)}")
    if family["WAYBEAM"] != OUR_WAYBEAM:
        raise BoardError(f"{name}: our Waybeam modules are written for {OUR_WAYBEAM} only, not {family['WAYBEAM']}")
    if family["AGENT"] not in AGENTS:
        raise BoardError(f"{name}: the station builds no agent for {family['AGENT']}")
    check_ramoops(board, family)
    return {"BOARD": name, **board, "family": family}


def defconfig(name: str, root: Path = ROOT) -> str:
    board = load(name, root)
    family = (root / "uhyliant/families" / board["FAMILY"] / "defconfig").read_text(encoding="utf8")
    family = family.replace("@LINUX_COMMIT@", board["family"]["LINUX_COMMIT"])
    if not board["RAMOOPS_ADDR"]:
        family = family.replace(
            '"$(BR2_EXTERNAL_GENERAL_PATH)/package/uhyliant-base/linux-ramoops.patch ', '"'
        )
    own = (
        f"# {name}: uhyliant/boards/{name}.conf\n"
        f'BR2_OPENIPC_SOC_MODEL="{board["SOC"]}"\n'
        f'BR2_OPENIPC_SNS_MODEL="{board["SENSOR"]}"\n'
        f'BR2_OPENIPC_FLASH_SIZE="{board["FLASH_MB"]}"\n'
    )
    return (root / "uhyliant/configs/common.defconfig").read_text(encoding="utf8") + "\n" + family + "\n" + own


def marks(board: dict) -> dict[str, str]:
    return {
        "BOARD": board["BOARD"],
        "IRCUT_PINS": board["IRCUT_PINS"],
        "POWER_REG": board["family"]["POWER_REG"],
        "WDT_REG": board["family"]["WDT_REG"],
        "RAMOOPS_ADDR": board["RAMOOPS_ADDR"],
        "RAMOOPS_NODE": board["RAMOOPS_ADDR"].lower().removeprefix("0x"),
    }


def render_text(text: str, board: dict) -> str:
    values = marks(board)
    return MARK.sub(lambda found: values[found.group(1)], text)


def render(board: dict, folder: Path) -> list[str]:
    """The marks in the text files under ``folder`` replaced in place; which files had any."""
    done = []
    for path in sorted(folder.rglob("*")):
        if path.is_symlink() or not path.is_file():
            continue
        data = path.read_bytes()
        try:
            text = data.decode("utf8")
        except UnicodeDecodeError:
            continue
        new = render_text(text, board)
        if new != text:
            path.write_bytes(new.encode("utf8"))
            done.append(path.relative_to(folder).as_posix())
    return done


def env(board: dict) -> str:
    """Shell lines for build.sh; UH_WAYBEAM_WITHOUT is exported for waybeam-pip.mk."""
    values = {
        "BOARD_STATE": board["STATE"],
        "FAMILY": board["FAMILY"],
        "VENDOR": board["family"]["VENDOR"],
        "LINUX_COMMIT": board["family"]["LINUX_COMMIT"],
        "TOOLCHAIN_URL": board["family"]["TOOLCHAIN_URL"],
        "TOOLCHAIN_SHA256": board["family"]["TOOLCHAIN_SHA256"],
        "UH_WAYBEAM_WITHOUT": board["WITHOUT"],
    }
    lines = [f"{key}={shlex.quote(value)}" for key, value in values.items()]
    return "\n".join([*lines, "export UH_WAYBEAM_WITHOUT"]) + "\n"


def matrix(which: str = "supported", root: Path = ROOT) -> list[str]:
    boards = [load(name, root) for name in names(root)]
    return [b["BOARD"] for b in boards if which in ("all", b["STATE"])]


def release(built: Path, folder: Path, root: Path = ROOT) -> list[str]:
    """Every supported board's files from ``built``/<board>/ into ``folder``; the names, for SHA256SUMS and the page.

    The packages carry the chip in their name already; the other files of every board but the first get it too."""
    folder.mkdir(parents=True, exist_ok=True)
    done: list[str] = []
    for name in matrix("supported", root):
        for path in sorted((built / name).iterdir()):
            mark = name.removesuffix("_uhyliant")
            stem, dot, ending = path.name.partition(".")
            new = path.name if name == FIRST or path.suffix == ".tgz" else f"{stem}.{mark}{dot}{ending}"
            if new in done:
                raise BoardError(f"two release files are called {new}")
            shutil.copyfile(path, folder / new)
            done.append(new)
    images = [x for x in done if x.endswith((".bin", ".tgz"))]
    sums = [f"{hashlib.sha256((folder / x).read_bytes()).hexdigest()}  {x}\n" for x in images]
    (folder / "SHA256SUMS").write_text("".join(sums), encoding="utf8", newline="\n")
    return [*done, "SHA256SUMS"]


def main(argv: list[str]) -> int:
    # The build runs on Linux: the same line ends wherever this is called from.
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf8", newline="\n")
    try:
        if argv == ["list"]:
            for name in names():
                board = load(name)
                print(f"{name}: {board['SOC'].upper()} + {board['SENSOR'].upper()}, {board['STATE']}")
        elif argv[:1] == ["env"] and len(argv) == 2:
            print(env(load(argv[1])), end="")
        elif argv[:1] == ["defconfig"] and len(argv) == 2:
            print(defconfig(argv[1]), end="")
        elif argv[:1] == ["render"] and len(argv) == 3:
            for name in render(load(argv[1]), Path(argv[2])):
                print(f"boards: {argv[1]}'s values in {name}")
        elif argv[:1] == ["matrix"] and argv[1:] in ([], ["supported"], ["experimental"], ["all"]):
            print(json.dumps(matrix(*argv[1:])))
        elif argv[:1] == ["release"] and len(argv) == 3:
            print("\n".join(release(Path(argv[1]), Path(argv[2]))))
        else:
            print(__doc__, file=sys.stderr)
            return 2
    except BoardError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
