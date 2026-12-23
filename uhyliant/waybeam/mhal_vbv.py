#!/usr/bin/env python3
"""The encoder driver (SigmaStar's mhal.ko, infinity6e): the rate control's window never longer than 1 s.

The driver gives the encoder a rate window (VBV) as long as the GOP, cut only at 25 000 ms. Every camera with a usual GOP
of 1 s runs with 1000 ms; ours has a GOP of 30 s (a key frame only when somebody needs one), so it ran with 25 000 ms.
Linux's own driver of the same encoder (Chips&Media wave5) takes 10...3000 ms and refuses the rest. Bench 2.1.48 bug 1:
the main video fell to 13-17 kbit/s of the 1029 set for minutes, after stretches above the set rate. That the long
window causes it is the best-supported explanation, NOT proven: the rate control is closed code inside the encoder.

The window cannot be set on its own (the driver computes it from the GOP each time the bitrate is written), and a GOP of
1 s would bring back a big key frame every second. So the limit itself is changed: one instruction, `movw r1, #25000`,
in the driver's two places (CBR; VBR/AVBR), checked by the file's SHA-256 and the exact count. Any other driver stops
the build: look at it anew before changing the numbers here.

    mhal_vbv.py <mhal.ko>            patch in place (already patched = nothing to do)
    mhal_vbv.py --check <mhal.ko>    exit 0 only for a patched one
"""

import hashlib
import sys
from pathlib import Path

VENDOR_SHA256 = "0611471e7a87dd325fbc96b4548d6e3f3f710ed3a46925ef7207ca1b4cd75971"
VENDOR_MS = 25000
WINDOW_MS = 1000
PLACES = 2


def movw_r1(value):
    """Thumb-2 `movw r1, #value` (encoding T3), as it lies in the file."""
    first = 0xF240 | ((value >> 11) & 1) << 10 | value >> 12
    second = ((value >> 8) & 7) << 12 | 1 << 8 | value & 0xFF
    return first.to_bytes(2, "little") + second.to_bytes(2, "little")


def patch(data, vendor_sha256=VENDOR_SHA256):
    found = hashlib.sha256(data).hexdigest()
    if found != vendor_sha256:
        sys.exit(f"mhal_vbv: another encoder driver ({found}): look at its rate window anew")
    old, new = movw_r1(VENDOR_MS), movw_r1(WINDOW_MS)
    if data.count(old) != PLACES:
        sys.exit(f"mhal_vbv: the limit found {data.count(old)} times (need {PLACES})")
    return data.replace(old, new)


def patched(data):
    return data.count(movw_r1(VENDOR_MS)) == 0 and data.count(movw_r1(WINDOW_MS)) >= PLACES


def main(argv):
    if len(argv) == 3 and argv[1] == "--check":
        if not patched(Path(argv[2]).read_bytes()):
            sys.exit(f"mhal_vbv: {argv[2]}: the vendor's 25-s rate window is in it")
        return 0
    if len(argv) != 2:
        sys.exit(__doc__)
    path = Path(argv[1])
    data = path.read_bytes()
    if patched(data):
        print(f"mhal_vbv: {path}: patched already")
        return 0
    path.write_bytes(patch(data))
    print(f"mhal_vbv: {path}: rate window at most {WINDOW_MS} ms")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
