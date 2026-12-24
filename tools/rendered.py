"""Our overlay with a board's values in it (tools/boards.py render), as build.sh puts it into the image: for tests."""

from __future__ import annotations

import atexit
import shutil
import tempfile
from pathlib import Path

import boards

SOURCE = boards.ROOT / "uhyliant/package/uhyliant-base/overlay"


def overlay(board: str = boards.FIRST) -> Path:
    folder = Path(tempfile.mkdtemp(prefix=f"overlay-{board}-"))
    atexit.register(shutil.rmtree, folder, True)
    shutil.copytree(SOURCE, folder / "overlay")
    boards.render(boards.load(board), folder / "overlay")
    return folder / "overlay"
