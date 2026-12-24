"""The encoder driver's rate-control window (families/infinity6e/mhal_vbv.py): patched exactly, or the build stops."""

from __future__ import annotations

import hashlib
import importlib.util
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent.parent / "uhyliant/families/infinity6e/mhal_vbv.py"
spec = importlib.util.spec_from_file_location("mhal_vbv", SCRIPT)
vbv = importlib.util.module_from_spec(spec)
spec.loader.exec_module(vbv)


def module(sites=2, pad=64):
    """A stand-in for the driver: the constant's instruction between other code."""
    return b"\x7fELF" + b"\x00\xbf" * pad + (vbv.movw_r1(25000) + b"\x11\x22\x33\x44" * 9) * sites


class Vbv(unittest.TestCase):
    def test_the_instruction_is_thumb2_movw_r1(self):
        # what the vendor's compiler wrote for 25000, and arm-linux-gnueabihf-as for the others
        self.assertEqual(vbv.movw_r1(25000).hex(), "46f2a811")
        self.assertEqual(vbv.movw_r1(1000).hex(), "40f2e831")
        self.assertEqual(vbv.movw_r1(3000).hex(), "40f6b831")

    def test_both_places_change_and_nothing_else(self):
        old = module()
        new = vbv.patch(old, hashlib.sha256(old).hexdigest())
        self.assertEqual(len(new), len(old))
        self.assertEqual(new.count(vbv.movw_r1(vbv.WINDOW_MS)), 2)
        self.assertEqual(new.count(vbv.movw_r1(25000)), 0)
        self.assertEqual(new.replace(vbv.movw_r1(vbv.WINDOW_MS), vbv.movw_r1(25000)), old)

    def test_another_driver_stops_the_build(self):
        with self.assertRaises(SystemExit):
            vbv.patch(module(), "00" * 32)
        for sites in (0, 1, 3):
            old = module(sites)
            with self.assertRaises(SystemExit):
                vbv.patch(old, hashlib.sha256(old).hexdigest())

    def test_the_window_is_one_the_chip_takes(self):
        self.assertTrue(10 <= vbv.WINDOW_MS <= 3000)  # Linux's own driver of this encoder (wave5) refuses the rest

    def test_check_tells_a_vendor_driver_from_ours(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "mhal.ko"
            path.write_bytes(module())
            run = [sys.executable, str(SCRIPT), "--check", str(path)]
            self.assertNotEqual(subprocess.run(run, capture_output=True).returncode, 0)
            path.write_bytes(module().replace(vbv.movw_r1(25000), vbv.movw_r1(vbv.WINDOW_MS)))
            self.assertEqual(subprocess.run(run, capture_output=True).returncode, 0)


if __name__ == "__main__":
    unittest.main()
