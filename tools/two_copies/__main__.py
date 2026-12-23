"""The table of power cuts: python3 -m two_copies LOADER BUSYBOX_DIR [PART/PARTS] (from tools/, on Linux).

Every PART is a share of the scenarios that needs no other one."""

import sys
import tempfile
import time
from pathlib import Path

from .camera import Image, Loader
from .powercut import Bench, build, cut_everywhere, scenarios, table


def main() -> None:
    loader, busybox = Path(sys.argv[1]), Path(sys.argv[2]) / "busybox"
    with tempfile.TemporaryDirectory(prefix="uhc-") as name:
        where, began = Path(name), time.time()
        old = Image.make("2.1.48", knows=False)
        first, second, third = (Image.make(v) for v in ("2.1.49", "2.1.50", "2.1.51"))
        stock = Image.make("стандартна", knows=False, rootfs=8_000_000)
        bench = Bench(Loader(loader, where / "starts"), busybox, *build(where), [old, first, second, third, stock], where)
        jobs = scenarios(bench, old, first, second, third, stock)
        print(f"{len(jobs)} scenarios, {time.time() - began:.0f} s", file=sys.stderr)
        part, parts = map(int, (sys.argv[3] if len(sys.argv) > 3 else "1/1").split("/"))
        jobs = jobs[part - 1 :: parts]

        def told(words):
            print(f"{time.time() - began:.0f} s: {words}", file=sys.stderr, flush=True)

        steps = cut_everywhere(bench, jobs, told)
        print(table(steps))
        print(f"{sum(step.cuts for step in steps)} cuts, {time.time() - began:.0f} s", file=sys.stderr)


main()
