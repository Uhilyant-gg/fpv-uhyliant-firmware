"""S00uhfc starts the camera's own flight controller scan in the background; S94uhfc holds Waybeam back until it is done
(the scan itself, `uhagent --scan-fc`, is tested in the station's repository: src/app/test_fc_scan.py)."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

INIT = Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay/etc/init.d"


@unittest.skipUnless(shutil.which("sh"), "needs sh")
class UhfcTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhfc-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        (self.root / "bin").mkdir()
        for name, text in (("logger", 'echo "logger $*" >>"$UHT/calls"\n'), ("usleep", "exit 0\n")):
            path = self.root / "bin" / name
            path.write_text("#!/bin/sh\n" + text, newline="\n")
            path.chmod(0o755)
        self.state = self.root / "state"

    def agent(self, text):
        path = self.root / "uhagent"
        path.write_text("#!/bin/sh\n" + text, newline="\n")
        path.chmod(0o755)
        return path

    def run_it(self, script, *args, **env):
        full = dict(
            os.environ,
            UHT=str(self.root),
            PATH=f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}",
            UHFC_STATE=str(self.state),
            UHFC_AGENT=str(self.root / "uhagent"),
            **env,
        )
        shell = os.environ.get("UHWG_SH", "sh").split()
        done = subprocess.run([*shell, str(INIT / script), *args], capture_output=True, text=True, env=full, timeout=30)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done

    def wait_state(self):
        for _ in range(100):
            if self.state.exists() and self.state.read_text():
                return self.state.read_text()
            time.sleep(0.05)
        return ""

    def calls(self):
        path = self.root / "calls"
        return path.read_text() if path.exists() else ""

    def test_the_scan_runs_with_the_ports_held_and_its_old_result_is_gone(self):
        self.state.write_text("status=found\nport=/dev/ttyS9\n")  # from the last boot? /tmp is empty at boot anyway
        self.agent('echo "$*" >"$UHT/args"\necho status=none >"$UHFC_STATE"\n')
        self.run_it("S00uhfc", "start")
        self.assertEqual(self.wait_state(), "status=none\n")
        self.assertEqual((self.root / "args").read_text().strip(), "--scan-fc --hold")

    def test_a_scan_that_fails_still_lets_the_camera_start(self):
        self.agent("exit 3\n")
        self.run_it("S00uhfc", "start")
        self.assertEqual(self.wait_state(), "status=failed\n")

    def test_waybeam_waits_for_the_result(self):
        self.state.write_bytes(b"status=found\nport=/dev/ttyS3\nbaud=115200\nprotocol=MSP\n")
        self.run_it("S94uhfc", "start")
        self.assertIn("status=found port=/dev/ttyS3 baud=115200 protocol=MSP", self.calls())

    def test_waybeam_starts_anyway_after_the_limit(self):
        started = time.monotonic()
        self.run_it("S94uhfc", "start", UHFC_WAIT="3")
        self.assertLess(time.monotonic() - started, 10)
        self.assertIn("did not finish in time", self.calls())


if __name__ == "__main__":
    unittest.main()
