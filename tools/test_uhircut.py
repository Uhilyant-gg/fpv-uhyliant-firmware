"""uhircut (the IR-cut filter's pins on Uhiles) with a stand-in U-Boot environment (fw_printenv / fw_setenv)."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import rendered  # noqa: E402

UHIRCUT = rendered.overlay() / "usr/bin/uhircut"

FW_PRINTENV = """#!/bin/sh
[ "$1" = -n ] && shift
f="$UHENV/$1"
[ -f "$f" ] || exit 1
cat "$f"
"""
FW_SETENV = """#!/bin/sh
if [ -n "$2" ]; then echo "$2" >"$UHENV/$1"; else rm -f "$UHENV/$1"; fi
"""


@unittest.skipUnless(shutil.which("sh"), "needs sh")
class UhircutTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhircut-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        (self.root / "env").mkdir()
        (self.root / "bin").mkdir()
        for name, text in (("fw_printenv", FW_PRINTENV), ("fw_setenv", FW_SETENV)):
            path = self.root / "bin" / name
            path.write_text(text, newline="\n")
            path.chmod(0o755)

    def run_it(self, *args, script=UHIRCUT):
        env = dict(os.environ, UHENV=str(self.root / "env"), PATH=f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}")
        shell = os.environ.get("UHWG_SH", "sh").split()
        return subprocess.run([*shell, str(script), *args], capture_output=True, text=True, env=env, timeout=30)

    def test_a_fresh_camera_has_the_boards_pins(self):
        done = self.run_it()
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(done.stdout.split(), ["23", "24"])

    def test_a_board_whose_pins_are_not_known_has_none(self):
        """SSC30KD: not in OpenIPC's GPIO table. A guessed pin could drive something else, the station can set them."""
        self.assertEqual(self.run_it(script=rendered.overlay("ssc30kd_uhyliant") / "usr/bin/uhircut").stdout.split(), [])

    def test_the_stations_pins_win_and_can_be_taken_back(self):
        self.assertEqual(self.run_it("set", "78,79").returncode, 0)
        self.assertEqual((self.root / "env/uh_ircut").read_text().strip(), "78,79")
        self.assertEqual(self.run_it().stdout.split(), ["78", "79"])
        self.assertEqual(self.run_it("set").returncode, 0)
        self.assertEqual(self.run_it().stdout.split(), ["23", "24"])

    def test_ir_leds_only_when_their_pin_was_set(self):
        self.assertNotIn("led=", self.run_it().stdout, "no guessed pin")
        self.assertEqual(self.run_it("led", "60").returncode, 0)
        self.assertEqual(self.run_it().stdout.split(), ["23", "24", "led=60"])
        for bad in ("600", "a", "6;reboot", "-1", ""):
            if bad:
                self.assertEqual(self.run_it("led", bad).returncode, 2, bad)
        (self.root / "env/uh_irled").write_text("$(reboot)\n")
        self.assertEqual(self.run_it().stdout.split(), ["23", "24"])
        self.run_it("led", "60")
        self.assertEqual(self.run_it("led").returncode, 0)
        self.assertEqual(self.run_it().stdout.split(), ["23", "24"])

    def test_bad_pins_are_refused_and_a_bad_setting_is_ignored(self):
        for bad in ("78", "78,78", "1,600", "a,b", "1,2,3", "1;reboot,2", "-1,2"):
            self.assertEqual(self.run_it("set", bad).returncode, 2, bad)
        self.assertFalse((self.root / "env/uh_ircut").exists())
        (self.root / "env/uh_ircut").write_text("$(reboot),1\n")
        self.assertEqual(self.run_it().stdout.split(), ["23", "24"])


if __name__ == "__main__":
    unittest.main()
