"""The power goes at every erase and every write of the flash: before it, in the middle of it and after it.

A scenario runs once and its writes are noted (camera.py). Every state the chip could be left in is then built anew and
the camera is switched on: the loader, the kernel's partitions, /init, uhupgrade's guard and judge, until it stays up.
"""

from __future__ import annotations

import hashlib
import multiprocessing
import os
import random
import shutil
import subprocess
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

from .camera import (
    KEYS,
    WAYBEAM,
    A_KERNEL,
    A_ROOTFS,
    B_ROOTFS,
    BLOCK,
    COPY,
    ENV,
    GOOD,
    ROOTFS_SIZE,
    TRIES,
    Camera,
    Image,
    make_env,
    msp_status,
    read_env,
    region,
    round_up,
    video_starts,
)

# Winbond W25Q128: a 64 KiB block is erased in 0.15 s (2 s at most) and programmed in 0.1 s (0.77 s at most).
ERASE_S, PROGRAM_S = 0.15, 0.10
SMALL = (ENV, COPY, GOOD, TRIES)  # sectors with one block that decides: cut at many more places


@dataclass
class Scenario:
    """Writes that happen one after another, and what a camera must be after a cut in any of them."""

    name: str
    before: bytes
    writes: list[tuple[int, bytes | None]]
    settings: dict
    versions: set[str]  # any of these may run in the end
    station: bool = True
    files: int = 0  # not writes of the flash but changes of the settings' files in the next start: this many
    whole: bool = False  # images larger than a copy: every state is its own


@dataclass
class Step:
    """Neighbouring writes of one region of the chip."""

    scenario: str
    region: str
    blocks: int = 0
    seconds: float = 0.0
    cuts: int = 0
    ends: dict = field(default_factory=dict)  # what the camera is afterwards -> number of cuts


def torn(at: int, old: bytes, data: bytes | None) -> list[bytes]:
    """The block after a cut in the middle of its erase (data None) or its program. old = the block before."""
    noise = random.Random(at)
    if data is None:
        half = b"\xff" * (BLOCK // 2) + old[BLOCK // 2 :]
        if at not in SMALL:
            return [half]
        # The chip first programs the block to zeros, then lifts all bits: any mixture may stay.
        weak = bytes(a | b for a, b in zip(old, noise.randbytes(BLOCK)))
        return [half, old[: BLOCK // 2] + b"\xff" * (BLOCK // 2), bytes(BLOCK), noise.randbytes(BLOCK), weak]
    size = len(data)
    if size < BLOCK or at not in SMALL:
        places = [size // 2] if size == BLOCK else [1, size // 2, size - 1]
        ends = [data[:place] + old[place:size] for place in places]
        if size < BLOCK:  # the loader's mark: some of its bits did not take
            ends.append(bytes(a & (b | n) for a, b, n in zip(old, data, noise.randbytes(size))))
        return [end + old[size:] for end in ends]
    # Whole records, half records, single words of them, and a last page whose bits are only partly programmed.
    places = [1, 4, 256, 4096, BLOCK // 2, 0xFF00, *range(0xFF01, 0xFF14), 0xFFFF]
    ends = [data[:place] + b"\xff" * (BLOCK - place) for place in places]
    ends.append(data[:0xFF00] + bytes(b | n for b, n in zip(data[0xFF00:], noise.randbytes(256))))
    return ends


def states(scenario: Scenario):
    """(number of the write, chip) for every state a cut can leave, the untouched one first (-1). The chip is one live
    buffer: look at it before the next step."""
    chip = bytearray(scenario.before)
    yield -1, chip
    for n, (at, data) in enumerate(scenario.writes):
        start = at // BLOCK * BLOCK
        old = bytes(chip[start : start + BLOCK])
        if data is not None and at != start:
            inner = at - start
            cuts = [old[:inner] + part for part in torn(at, old[inner:], data)]
        else:
            cuts = torn(at, old, data)
        for cut in cuts:
            chip[start : start + BLOCK] = cut
            yield n, chip
        chip[start : start + BLOCK] = old
        if data is None:
            chip[start : start + BLOCK] = b"\xff" * BLOCK
        elif old[at - start : at - start + len(data)] == b"\xff" * len(data):
            chip[at : at + len(data)] = data
        else:
            chip[at : at + len(data)] = bytes(a & b for a, b in zip(chip[at : at + len(data)], data))
        yield n, chip


class Bench:
    """Everything a worker needs to switch a camera on."""

    def __init__(self, loader, busybox: Path, dd: Path, file_cut: Path, images: list[Image], where: Path):
        self.loader, self.busybox, self.dd, self.images, self.where = loader, busybox, dd, images, where
        self.file_cut = file_cut

    def camera(self) -> Camera:
        where = Path(tempfile.mkdtemp(prefix="cam-", dir=self.where))
        shutil.rmtree(where)
        return Camera(where, self.loader, self.busybox, self.dd, self.images)

    def digest(self, chip: bytearray, whole: bool = False) -> str:
        """Equal for chips the camera cannot tell apart: of a root file system only its header and «is it whole, and
        whose» count (nothing reads it in a start: end_of() checks the reads of uhupgrade)."""
        out = hashlib.sha1()
        view = memoryview(chip)
        if whole:
            out.update(view)
            return out.hexdigest()
        images = [image for image in self.images if len(image.rootfs) <= ROOTFS_SIZE]
        size = round_up(max(len(image.rootfs) for image in images))
        at = 0
        for root in (A_ROOTFS, B_ROOTFS):
            out.update(view[at : root + 64])
            out.update(bytes(view[root : root + len(image.rootfs)] == image.rootfs for image in images))
            at = root + size
        out.update(view[at:])
        return out.hexdigest()


def build(where: Path) -> tuple[Path, Path]:
    """The two helpers in C: the flash behind «dd», the power cut in the middle of a file."""
    here = Path(__file__).resolve().parent
    dd, cut = where / "flash_dd", where / "file_cut.so"
    flags = ["gcc", "-O2", "-Wall", "-Wextra", "-Werror"]
    subprocess.run([*flags, "-o", dd, here / "flash_dd.c"], check=True)
    subprocess.run([*flags, "-shared", "-fPIC", "-o", cut, here / "file_cut.c", "-ldl"], check=True)
    return dd, cut


BENCH: Bench
JOBS: list[Scenario]


def end_of(chip: bytes, scenario: Scenario, cut: int = 0) -> str:
    """Switch the camera on until it stays up, twice; say what it is then. cut: the first start loses its power at
    that change of a settings' file."""
    camera = BENCH.camera()
    try:
        camera.station = scenario.station
        camera.chip.write_bytes(chip)
        if cut:
            camera.count_files, camera.cut = BENCH.file_cut, cut
            if camera.power_on() == "up" and camera.image.knows:
                camera.watch()
            camera.count_files = camera.cut = None
        reads = camera.where / "reads"
        camera.env["UHC_READS"] = str(reads)
        story = camera.run_up(12)
        if not story:
            return "не стартує"
        for line in reads.read_text().splitlines() if reads.exists() else []:
            at, size = map(int, line.split())
            for root in (A_ROOTFS, B_ROOTFS):
                if at < root + ROOTFS_SIZE - 2 * BLOCK and root < at + size and not scenario.whole:
                    raise AssertionError(f"uhupgrade read a root file system at 0x{at:x}: digest() is wrong")
        first = (camera.image.version, camera.settings(), camera.saved)
        if not camera.run_up(3):
            return "не стартує вдруге"
        version, settings, saved = camera.image.version, camera.settings(), camera.saved
        if (version, settings, saved) != first:
            return f"другий старт інший: {first[0]} → {version}"
        words = []
        if version not in scenario.versions:
            words.append("ЧУЖА ВЕРСІЯ")
        if not saved:
            words.append("НАЛАШТУВАННЯ ЛИШЕ В ПАМ’ЯТІ")
        elif any(settings.get(name) != text for name, text in scenario.settings.items()):
            words.append("НАЛАШТУВАННЯ ВТРАЧЕНО")
        if not video_starts(settings):
            words.append("ВІДЕО НЕ СТАРТУЄ")
        env = read_env(camera.read(ENV, BLOCK))
        if not env or "ethaddr" not in env:
            words.append("ЗАВАНТАЖУВАЧ БЕЗ АДРЕСИ КАМЕРИ")
        copies = "дві копії" if "uhslot=" in camera.args and camera.image.knows else "одна копія"
        return ", ".join([f"{version}, {copies}", *words])
    except subprocess.TimeoutExpired as error:
        (BENCH.where / f"endless-{os.getpid()}.bin").write_bytes(chip)
        shutil.copyfile(camera.chip, BENCH.where / f"endless-{os.getpid()}-now.bin")
        return f"НЕСКІНЧЕННО: uhupgrade {error.cmd[-1]} у версії {camera.image and camera.image.version}"
    finally:
        shutil.rmtree(camera.where, ignore_errors=True)


def look(job: int) -> list[tuple[int, str]]:
    scenario = JOBS[job]
    if scenario.files:
        return [(n, f"file {n}") for n in range(scenario.files)]
    return [(n, BENCH.digest(chip, scenario.whole)) for n, chip in states(scenario)]


def judge(task: tuple[int, tuple[int, ...]]) -> list[str]:
    """The ends of some states of one scenario, in their order."""
    job, wanted = task
    if JOBS[job].files:
        return [end_of(JOBS[job].before, JOBS[job], index + 1) for index in wanted]
    left, ends = set(wanted), []
    for index, (_, chip) in enumerate(states(JOBS[job])):
        if index in left:
            ends.append(end_of(chip, JOBS[job]))
            left.remove(index)
            if not left:
                break
    return ends


def cut_everywhere(bench: Bench, scenarios: list[Scenario], told=lambda words: None) -> list[Step]:
    global BENCH, JOBS
    BENCH, JOBS = bench, scenarios
    with multiprocessing.get_context("fork").Pool(min(os.cpu_count() or 2, 9)) as pool:
        looks = pool.map(look, range(len(scenarios)), chunksize=1)
        ends, tasks, total = {}, [], 0
        for job, seen in enumerate(looks):
            first = {}
            for index, (_, digest) in enumerate(seen):
                first.setdefault(digest, index)
            keys, total = list(first), total + len(first)
            tasks += [(job, keys[n : n + 8], tuple(first[key] for key in keys[n : n + 8])) for n in range(0, len(keys), 8)]
        for (job, keys, _), found in zip(tasks, pool.imap(judge, [(job, wanted) for job, _, wanted in tasks])):
            ends.update(zip(((job, key) for key in keys), found))
            if keys[-1] == list(dict.fromkeys(digest for _, digest in looks[job]))[-1]:
                told(f"{len(ends)} of {total} states, «{scenarios[job].name}» done")
    steps = []
    for job, (scenario, seen) in enumerate(zip(scenarios, looks)):
        last = None
        for n, digest in seen:
            if n < 0:
                continue
            at, data = (0, b"") if scenario.files else scenario.writes[n]
            where = "файли налаштувань" if scenario.files else region(at)
            if last is None or where != steps[-1].region:
                steps.append(Step(scenario.name, where))
            step = steps[-1]
            if scenario.files:
                step.blocks += 1
                last = n
            elif n != last:
                step.seconds += ERASE_S if data is None else PROGRAM_S * len(data) / BLOCK
                step.blocks += data is None or len(data) < BLOCK
                last = n
            step.cuts += 1
            end = ends[job, digest]
            step.ends[end] = step.ends.get(end, 0) + 1
    return steps


# What may be wrong with a camera after a cut, and the only places where it is accepted (scenario, region, words; ""
# = any). All of them are in the design's list of risks; anything else fails the run.
BAD = (
    "не стартує",
    "НЕСКІНЧЕННО",
    "другий старт",
    "ЧУЖА ВЕРСІЯ",
    "НАЛАШТУВАННЯ ВТРАЧЕНО",
    "НАЛАШТУВАННЯ ЛИШЕ В ПАМ’ЯТІ",
    "ВІДЕО НЕ СТАРТУЄ",
    "ЗАВАНТАЖУВАЧ БЕЗ АДРЕСИ КАМЕРИ",
)
KNOWN = (
    # The loader's settings are one block: 0.2 s, once in a camera's life for each.
    ("Запитання завантажувачу", "налаштування завантажувача", "ЗАВАНТАЖУВАЧ БЕЗ АДРЕСИ КАМЕРИ"),
    ("Перехід на дві копії", "налаштування завантажувача", "ЗАВАНТАЖУВАЧ БЕЗ АДРЕСИ КАМЕРИ"),
    # The packed settings go over the first block of the old settings part: 0.2 s, once at every change.
    ("Перехід на дві копії", "система A", "НАЛАШТУВАННЯ ВТРАЧЕНО"),
    ("Знову дві копії", "система A", "НАЛАШТУВАННЯ ВТРАЧЕНО"),
    # OpenIPC's /init erases the settings part and then writes them back from memory, as after every update until now.
    ("До однієї копії: перший старт: налаштування на місце", "", "НАЛАШТУВАННЯ ВТРАЧЕНО"),
    # The stock firmware lies over both copies.
    ("Стандартна прошивка (sysupgrade)", "", "не стартує"),
)


def unexpected(steps: list[Step]) -> list[str]:
    out = []
    for step in steps:
        for end, count in step.ends.items():
            for word in BAD:
                if word in end and not any(
                    scenario in ("", step.scenario) and where in ("", step.region) and word == words
                    for scenario, where, words in KNOWN
                ):
                    out.append(f"{step.scenario}, {step.region}: {end} ({count})")
    return out


def table(steps: list[Step]) -> str:
    rows = ["| Що робиться | Що пишеться | Блоків (файли: змін) | Приблизно, с | Обривів | Камера після обриву |", "|---|---|---|---|---|---|"]
    name = None
    for step in steps:
        ends = "; ".join(f"{end} ({count})" for end, count in sorted(step.ends.items(), key=lambda item: -item[1]))
        shown = "" if step.scenario == name else step.scenario
        name = step.scenario
        rows.append(f"| {shown} | {step.region} | {step.blocks} | {step.seconds:.1f} | {step.cuts} | {ends} |")
    return "\n".join(rows)


def scenarios(bench: Bench, old: Image, first: Image, second: Image, third: Image, stock: Image) -> list[Scenario]:
    """The life of one camera: asked, two copies, updates both ways, a way back, lost settings of the loader, one copy
    again, the stock firmware. «before» of every scenario is the chip as the camera itself left it."""
    out: list[Scenario] = []
    camera = bench.camera()
    packages = {image.version: image.package(bench.where / f"{image.version}.tgz") for image in (first, second, third)}
    settings = {KEYS: "ssh-ed25519 the station\n", "etc/uhyliant/wg.key": "the camera's own key\n"}
    mine = dict(settings, **{"etc/waybeam.json": WAYBEAM.replace("4096", "7000")})

    def expect(what, message):
        if not what:
            raise AssertionError(f"{message}\n{camera.said[-1500:]}")

    def noted(name, before, writes, *versions, **more):
        expect(writes, f"{name}: nothing was written")
        out.append(Scenario(name, before, writes, dict(settings), {v.version for v in versions}, camera.station, **more))

    def tool(name, *args, versions, end):
        before = camera.chip.read_bytes()
        camera.operations()
        camera.tool(*args)
        expect(f"done={end}" in camera.said and "reboot" in camera.events(), name)
        noted(name, before, camera.operations(), *versions)

    def start(name, *versions, judge=True):
        """The next start, piece by piece: the loader's mark, the settings put in place, their files, the judge."""
        before = camera.chip.read_bytes()
        expect(camera.power_on() == "up", f"{name}: no start")
        if camera.loader_writes:
            noted(f"{name}: завантажувач", before, camera.loader_writes, *versions)
        if camera.mounted:
            chip = bytearray(before)
            for at, data in camera.loader_writes:
                chip[at : at + len(data)] = data
            noted(f"{name}: налаштування на місце", bytes(chip), camera.mounted, *versions)
        if camera.image.knows and judge:
            chip = camera.chip.read_bytes()
            camera.operations()
            camera.watch()
            writes = camera.operations()
            if writes:
                noted(f"{name}: підтвердження", chip, writes, *versions)
        twin = bench.camera()
        twin.station, twin.count_files = camera.station, bench.file_cut
        twin.chip.write_bytes(before)
        if twin.power_on() == "up" and twin.image.knows:
            twin.watch()
        files = twin.count.stat().st_size if twin.count.exists() else 0
        if files:
            noted(f"{name}: файли", before, [(0, None)], *versions, files=files)
        shutil.rmtree(twin.where)

    camera.one_copy(old, mine)
    expect(camera.run_up() and camera.image == old, "the first start")
    tool("Запитання завантажувачу", "install", packages[first.version], versions=[old], end="probe")
    expect(camera.run_up() and "uhprobe=ok" in camera.args, "the loader's answer")
    tool("Перехід на дві копії", "install", packages[first.version], versions=[old, first], end="reboot")
    start("Перший старт копії B", old, first)
    expect(camera.run_up() and camera.status().get("good") == "b", "two copies")
    # The settings packed with the old image are made unusable (a station was taken away).
    before = camera.chip.read_bytes()
    camera.operations()
    expect(camera.tool("forget", "now") == 0, "forget")
    noted("Спаковані налаштування стираються", before, camera.operations(), first)
    camera.chip.write_bytes(before)
    settings["etc/uhyliant/later"] = "changed with two copies\n"
    camera.set("etc/uhyliant/later", settings["etc/uhyliant/later"])
    for image, before, where in ((second, first, "A"), (third, second, "B")):
        tool(f"Оновлення в копію {where}", "install", packages[image.version], versions=[before, image], end="reboot")
        start(f"Пробний старт копії {where}", before, image)
        expect(camera.run_up() == [f"up:{image.version}"] and camera.status()["state"] == "ok", "the update")
    # A new image nobody hears: three starts, then the good copy.
    camera.station = False
    tool("Оновлення, яке не вдасться", "install", packages[first.version], "older", versions=[third], end="reboot")
    # Nobody can say whether it flies: no restart, the tries are marked as used.
    chip = camera.chip.read_bytes()
    camera.protocol, camera.wire = "", b""
    expect(camera.power_on() == "up" and camera.image == first, "the trial start")
    before = camera.chip.read_bytes()
    camera.operations()
    (camera.root / "proc/uptime").write_text("900.00 1\n")
    camera.tool("judge")
    noted("Невдала спроба без перезапуску", before, camera.operations(), third)
    expect(camera.run_up() == [f"up:{third.version}"], "the next start is the good copy's")
    camera.protocol, camera.wire = "MSP", msp_status(False)
    camera.chip.write_bytes(chip)
    for n in (1, 2, 3):
        start(f"Невдала спроба {n}", third)
        expect(camera.image == first and camera.events(), "a trial that ends by a restart")
    start("Повернення на справну копію", third)
    expect(camera.image == third and camera.status()["state"] == "failed", "the way back")
    camera.station = True
    # A new image over the refused one, whose tries are all used.
    chip = camera.chip.read_bytes()
    tool("Оновлення після невдалого", "install", packages[second.version], "older", versions=[third, second], end="reboot")
    camera.chip.write_bytes(chip)
    expect(camera.run_up() and camera.image == third, "the chip put back")
    # The loader's settings lost: its own defaults start copy A, whose guard puts them back.
    chip = camera.chip.read_bytes()
    camera.write(ENV, bytes(BLOCK))
    before = camera.chip.read_bytes()
    camera.operations()
    expect(camera.power_on() == "again", "the guard's repair")
    noted("Втрачені налаштування завантажувача", before, camera.loader_writes + camera.operations(), third)
    expect(camera.run_up() and camera.image == third, "after the guard's repair")
    # They change (fw_setenv): the judge of the next start copies them.
    env = read_env(camera.read(ENV, BLOCK))
    camera.write(ENV, make_env(dict(env, uhyliant="1")))
    expect(camera.power_on() == "up", "a changed environment")
    before = camera.chip.read_bytes()
    camera.operations()
    camera.watch()
    noted("Нова копія налаштувань завантажувача", before, camera.operations(), third)
    # One copy again, then the stock firmware.
    tool("До однієї копії: B → A", "leave", versions=[third], end="reboot")
    start("До однієї копії: пробний старт A", third)
    expect(camera.run_up() and camera.status()["slot"] == "a", "copy A")
    tool("До однієї копії", "leave", versions=[third], end="one-copy")
    start("До однієї копії: перший старт", third)
    expect(camera.run_up() and camera.status()["layout"] == "one", "one copy")
    chip = camera.chip.read_bytes()
    # Two copies again: here the old firmware has a guard of its own, which must not take a half-made change for two copies.
    camera.tool("install", packages[first.version], "older")
    expect(camera.run_up() and "uhprobe=ok" in camera.args and camera.image == third, "the loader's answer again")
    tool("Знову дві копії", "install", packages[first.version], "older", versions=[third, first], end="reboot")
    camera.chip.write_bytes(chip)
    writes = []
    for n in range(0, len(stock.firmware), BLOCK):
        writes += [(A_KERNEL + n, None), (A_KERNEL + n, stock.firmware[n : n + BLOCK])]
    out.append(Scenario("Стандартна прошивка (sysupgrade)", chip, writes, {}, {third.version, stock.version}, whole=True))
    shutil.rmtree(camera.where)
    return out
