#!/usr/bin/env python3
"""Every source file the image is built from is the one in downloads.sha256 (audit 2.1.48, W16).

Buildroot checks the hashes of its own packages, but not of OpenIPC's (no .hash file: a warning only), and the cache of
downloads is shared by every CI run. So the whole folder is checked before the build.

    check_downloads.py prune <folder> <list>    remove what is changed or not in the list (an old cache)
    check_downloads.py check <folder> <list>    exit 1 and say what differs
"""

from __future__ import annotations

import hashlib
import sys
from pathlib import Path


def read_list(path: Path) -> dict[str, str]:
    lines = [x for x in path.read_text(encoding="utf8").splitlines() if x.strip() and not x.startswith("#")]
    return {name: digest for digest, name in (line.split(None, 1) for line in lines)}


def files(folder: Path) -> dict[str, str]:
    """What is built from: not Buildroot's lock files and not its git clones (it packs those into the listed files)."""
    found = {}
    for path in sorted(folder.rglob("*")):
        parts = path.relative_to(folder).parts
        if path.is_file() and "git" not in parts[:-1] and path.name not in (".lock", "git.readme"):
            with path.open("rb") as data:
                found["/".join(parts)] = hashlib.file_digest(data, "sha256").hexdigest()
    return found


def prune(folder: Path, wanted: dict[str, str]) -> None:
    for name, digest in files(folder).items():
        if wanted.get(name) != digest:
            print(f"removed from the downloads: {digest}  {name}")
            (folder / name).unlink()


def problems(folder: Path, wanted: dict[str, str]) -> list[str]:
    # A listed file that is not there was not needed (cmake: taken from the machine when it has one).
    out = []
    for name, digest in files(folder).items():
        if name not in wanted:
            out.append(f"not in the list: {digest}  {name}")
        elif wanted[name] != digest:
            out.append(f"changed: {digest}  {name}")
    return out


def main(argv: list[str]) -> int:
    what, folder, wanted = argv[0], Path(argv[1]), read_list(Path(argv[2]))
    if what == "prune":
        prune(folder, wanted)
        return 0
    wrong = problems(folder, wanted)
    for line in wrong:
        print(line)
    if wrong:
        print("ERROR: the sources are not the pinned ones: look why, then change downloads.sha256", file=sys.stderr)
        return 1
    print("downloads: every file as pinned")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
