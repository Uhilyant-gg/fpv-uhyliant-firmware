#!/usr/bin/env python3
"""Adds our picture-in-picture (uh_pip), anti-flicker (uh_flicker) and picture settings (uh_picture) to the pinned Waybeam tree: copies the sources, hooks start/stop into the
Star6E pipeline and the build. Also our resilience preset «uhyliant» (owner, 2026-12-07: the 1 Hz stutter): intra
refresh at Waybeam's «balanced» wave (~0.5 s), no SVC-T (OSD-safe), and a GOP so long that a full frame comes only at
the start and when the station asks for one after a loss (/request/idr); 30 s is only a safety net. Every anchor must occur exactly once, else the build stops (the pinned Waybeam moved).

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
        "STAR6E_ONLY_SRC := src/uh_pip.c src/uh_pip_core.c src/uh_flicker.c src/uh_flicker_core.c src/uh_picture.c src/uh_picture_core.c src/star6e_output.c",
    ),
    ("src/star6e_pipeline.c", '#include "debug_osd.h"\n', '#include "debug_osd.h"\n#include "uh_flicker.h"\n#include "uh_picture.h"\n#include "uh_pip.h"\n'),
    (
        "src/star6e_pipeline.c",
        '\t\t\tfprintf(stderr, "WARNING: debug OSD requested but MI_RGN unavailable\\n");\n\t\t}\n\t}\n',
        '\t\t\tfprintf(stderr, "WARNING: debug OSD requested but MI_RGN unavailable\\n");\n\t\t}\n\t}\n'
        "\t/* FPV Uhyliant: picture-in-picture with a USB camera (overlay on port0, port1 while swapped). */\n"
        "\tuh_pip_start(state->image_width, state->image_height, state->debug_osd != NULL);\n"
        "\t/* FPV Uhyliant: AE anti-flicker at the mains frequency (50 Hz by default; the IMX335 bin has 60). */\n"
        "\tuh_flicker_start();\n"
        "\t/* FPV Uhyliant: picture settings from the station (brightness, contrast, saturation, 3DNR, WDR). */\n"
        "\tuh_picture_start();\n",
    ),
    (
        "src/venc_config.c",
        '\t\t{ "patrol",     "balanced", 0, 0, 4.0 },\n',
        '\t\t{ "patrol",     "balanced", 0, 0, 4.0 },\n'
        '\t\t{ "uhyliant",   "balanced", 0, 0, 30.0 },  /* FPV Uhyliant: intra refresh, IDR on request only */\n',
    ),
    (
        "src/venc_api.c",
        '"fpv, ltr, ltr:<1-255>";',
        '"fpv, ltr, ltr:<1-255>, uhyliant";',
    ),
    (
        # Sound from the camera's microphone (owner, 2026-12-09: mandatory). Waybeam leaves libopus on its defaults
        # (≈50 kbit/s, the heaviest encoder); ours: ≈24 kbit/s, in-band FEC for a lossy link, light on the CPU.
        "src/audio_codec.c",
        "\t\taudio_codec_opus_teardown(opus);\n\t\treturn -1;\n\t}\n\treturn 0;\n}\n",
        "\t\taudio_codec_opus_teardown(opus);\n\t\treturn -1;\n\t}\n"
        "\t/* FPV Uhyliant: the microphone's sound for the station (~24 kbit/s, FEC, light on the CPU). */\n"
        "\t{\n"
        "\t\tint (*ctl)(void *, int, ...) = (int (*)(void *, int, ...))(uintptr_t)dlsym(opus->lib,\n"
        '\t\t\t"opus_encoder_ctl");\n'
        "\t\tif (ctl) {\n"
        "\t\t\tctl(opus->encoder, 4002 /* OPUS_SET_BITRATE */, (int32_t)24000);\n"
        "\t\t\tctl(opus->encoder, 4010 /* OPUS_SET_COMPLEXITY */, (int32_t)3);\n"
        "\t\t\tctl(opus->encoder, 4012 /* OPUS_SET_INBAND_FEC */, (int32_t)1);\n"
        "\t\t\tctl(opus->encoder, 4014 /* OPUS_SET_PACKET_LOSS_PERC */, (int32_t)10);\n"
        "\t\t}\n"
        "\t}\n"
        "\treturn 0;\n}\n",
    ),
    (
        "src/star6e_pipeline.c",
        "\tstar6e_luma_tap_stop(state->luma_tap);\n",
        "\tstar6e_luma_tap_stop(state->luma_tap);\n\n"
        "\t/* FPV Uhyliant: picture-in-picture off (port1 and the overlay) before the VPE ports go. */\n"
        "\tuh_pip_stop();\n"
        "\tuh_flicker_stop();\n"
        "\tuh_picture_stop();\n",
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
        "src/uh_picture.c",
        "src/uh_picture_core.c",
        "include/uh_picture.h",
        "include/uh_picture_core.h",
    ):
        shutil.copyfile(HERE / name, root / name)
    for rel, old, new in EDITS:
        path = root / rel
        text = path.read_text()
        count = text.count(old)
        if count != 1:
            sys.exit(f"uh_pip: {rel}: anchor found {count} times (need 1): {old.strip()[:60]!r}")
        path.write_text(text.replace(old, new))
    print("uh_pip, uh_flicker, uh_picture, resilience «uhyliant», Opus tuning: added to Waybeam")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
