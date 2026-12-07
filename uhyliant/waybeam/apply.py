#!/usr/bin/env python3
"""Adds our picture-in-picture (uh_pip) and anti-flicker (uh_flicker) to the pinned Waybeam tree: copies the sources, hooks start/stop into the
Star6E pipeline and the build. Every anchor must occur exactly once, else the build stops (the pinned Waybeam moved).

    apply.py <waybeam source dir>
"""

import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent

EDITS = [
    (
        "Makefile",
        "STAR6E_ONLY_SRC := src/star6e_output.c",
        "STAR6E_ONLY_SRC := src/uh_pip.c src/uh_pip_core.c src/uh_flicker.c src/uh_flicker_core.c src/star6e_output.c",
    ),
    ("src/star6e_pipeline.c", '#include "debug_osd.h"\n', '#include "debug_osd.h"\n#include "uh_flicker.h"\n#include "uh_pip.h"\n'),
    (
        "src/star6e_pipeline.c",
        '\t\t\tfprintf(stderr, "WARNING: debug OSD requested but MI_RGN unavailable\\n");\n\t\t}\n\t}\n',
        '\t\t\tfprintf(stderr, "WARNING: debug OSD requested but MI_RGN unavailable\\n");\n\t\t}\n\t}\n'
        "\t/* FPV Uhyliant: picture-in-picture with a USB camera (overlay on port0, port1 while swapped). */\n"
        "\tuh_pip_start(state->image_width, state->image_height, state->debug_osd != NULL);\n"
        "\t/* FPV Uhyliant: AE anti-flicker at the mains frequency (50 Hz by default; the IMX335 bin has 60). */\n"
        "\tuh_flicker_start();\n",
    ),
    (
        "src/star6e_pipeline.c",
        "\tstar6e_luma_tap_stop(state->luma_tap);\n",
        "\tstar6e_luma_tap_stop(state->luma_tap);\n\n"
        "\t/* FPV Uhyliant: picture-in-picture off (port1 and the overlay) before the VPE ports go. */\n"
        "\tuh_pip_stop();\n"
        "\tuh_flicker_stop();\n",
    ),
]


def main(argv):
    root = Path(argv[1])
    for name in (
        "src/uh_pip.c",
        "src/uh_pip_core.c",
        "include/uh_pip.h",
        "include/uh_pip_core.h",
        "src/uh_flicker.c",
        "src/uh_flicker_core.c",
        "include/uh_flicker.h",
        "include/uh_flicker_core.h",
    ):
        shutil.copyfile(HERE / name, root / name)
    for rel, old, new in EDITS:
        path = root / rel
        text = path.read_text()
        count = text.count(old)
        if count != 1:
            sys.exit(f"uh_pip: {rel}: anchor found {count} times (need 1): {old.strip()[:60]!r}")
        path.write_text(text.replace(old, new))
    print("uh_pip, uh_flicker: added to Waybeam")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
