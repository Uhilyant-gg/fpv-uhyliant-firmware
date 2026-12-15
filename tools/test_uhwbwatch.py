"""uhwbwatch (the video service started again when it dies) with stand-in camera commands."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

BIN = Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay/usr/bin"

# Stand-ins: each records its call in $UHT/calls and answers from files under $UHT.
STANDINS = {
    "logger": 'echo "logger $*" >>"$UHT/calls"\n',
    "pidof": 'for n in "$@"; do [ -f "$UHT/run_$n" ] && { echo 1; exit 0; }; done\nexit 1\n',
    "S95waybeam": 'echo "start $*" >>"$UHT/calls"\n[ -f "$UHT/starts_ok" ] && : >"$UHT/run_waybeam"\nexit 0\n',
}


@unittest.skipUnless(shutil.which("sh"), "needs sh")
class UhwbwatchTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhwb-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        for sub in ("bin", "run"):
            (self.root / sub).mkdir()
        for name, text in STANDINS.items():
            path = self.root / "bin" / name
            path.write_text("#!/bin/sh\n" + text, newline="\n")
            path.chmod(0o755)
        self.uptime(1000)
        (self.root / "waybeam.log").write_text("venc: started\nSegmentation fault\n")

    def uptime(self, seconds):
        (self.root / "uptime").write_text(f"{seconds}.00 1.00\n")

    def running(self, name="waybeam", on=True):
        path = self.root / f"run_{name}"
        if on:
            path.touch()
        else:
            path.unlink(missing_ok=True)

    def venc(self, fps="30.00"):
        """The encoder's proc file (SigmaStar layout); fps None = no file."""
        path = self.root / "mi_venc0"
        if fps is None:
            path.unlink(missing_ok=True)
            return
        path.write_text(
            "  ChnId  Width Height  CODEC  Profile\n      0   1280    720   H265        0\n"
            f"  ChnId  State  Fps_1s  kbps  Fps10s  kbps\n      0      1  {fps}  1065  {fps}  1070\n"
        )

    def calls(self):
        path = self.root / "calls"
        return path.read_text().splitlines() if path.exists() else []

    def starts(self):
        return [c for c in self.calls() if c.startswith("start")]

    def state(self):
        text = (self.root / "run/uhwbwatch.state").read_text()
        return dict(line.split("=", 1) for line in text.splitlines())

    def tick(self, times=1):
        env = dict(
            os.environ,
            UHT=str(self.root),
            PATH=f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}",
            UHWB_RUN=str(self.root / "run"),
            UHWB_INIT=str(self.root / "bin/S95waybeam"),
            UHWB_LOG=str(self.root / "waybeam.log"),
            UHWB_UPTIME=str(self.root / "uptime"),
            UHWB_VENC=str(self.root / "mi_venc0"),
        )
        shell = os.environ.get("UHWG_SH", "sh").split()
        for _ in range(times):
            done = subprocess.run(
                [*shell, str(BIN / "uhwbwatch"), "tick"], capture_output=True, text=True, env=env, timeout=30
            )
            self.assertEqual(done.returncode, 0, done.stderr)

    def test_a_running_service_is_left_alone(self):
        self.running()
        self.tick(5)
        self.assertEqual(self.starts(), [])
        self.assertEqual(self.state()["restarts"], "0")

    def test_the_respawn_child_counts_as_running(self):
        self.running("waybeam-resp")
        self.tick(5)
        self.assertEqual(self.starts(), [])

    def test_a_dead_service_is_started_again_and_logged(self):
        self.running()
        self.tick()
        self.running(on=False)
        (self.root / "starts_ok").touch()
        self.tick()
        self.assertEqual(self.starts(), [], "one missed look is no death")
        self.tick()
        self.assertEqual(self.starts(), ["start start"])
        log = "\n".join(self.calls())
        self.assertIn("starting it again, attempt 1", log)
        self.assertIn("waybeam.log: Segmentation fault", log)
        self.tick()
        self.assertIn("runs again", "\n".join(self.calls()))
        self.assertEqual(self.state()["restarts"], "1")

    def test_attempts_wait_1_2_5_then_10_seconds(self):
        self.running()
        self.tick()
        self.running(on=False)
        ticks_at = []
        for second in range(1, 60):
            before = len(self.starts())
            self.tick()
            if len(self.starts()) > before:
                ticks_at.append(second)
        gaps = [b - a for a, b in zip(ticks_at, ticks_at[1:])]
        self.assertEqual(ticks_at[0], 2)
        self.assertEqual(gaps[:5], [1, 2, 5, 10, 10])

    def test_a_start_that_stayed_up_resets_the_waits(self):
        self.running()
        self.tick()
        self.running(on=False)
        self.tick(2 + 1 + 2 + 5)  # attempts 1..4
        self.assertEqual(len(self.starts()), 4)
        self.running()
        self.tick(30)
        self.running(on=False)
        self.tick(2)
        self.tick()
        self.assertEqual(len(self.starts()), 6, "waits start from 1 s again")

    def test_nothing_at_boot_before_the_service_was_seen(self):
        self.uptime(20)
        self.tick(10)
        self.assertEqual(self.starts(), [])
        self.uptime(61)
        self.tick(2)
        self.assertEqual(self.starts(), ["start start"], "never seen but the boot is long over")

    def test_nothing_during_an_update_or_by_hand(self):
        self.running()
        self.tick()
        self.running(on=False)
        self.running("sysupgrade")
        self.tick(5)
        self.assertEqual(self.starts(), [])
        self.running("sysupgrade", on=False)
        (self.root / "run/uhwbwatch.off").touch()
        self.tick(5)
        self.assertEqual(self.starts(), [])

    # --- the process lives, the encoder gives no frames ---

    def test_frames_flowing_or_unknown_are_left_alone(self):
        self.running()
        self.venc("30.00")
        self.tick(100)
        self.venc(None)  # no proc file = no judgement
        self.tick(100)
        self.venc("abc")
        self.tick(100)
        self.assertEqual(self.starts(), [])
        self.assertEqual(self.state()["frozen"], "0")

    def test_no_frames_for_a_while_restarts_waybeam_with_its_log(self):
        self.running()
        self.venc("0.00")
        self.tick(25 + 7)  # the processes' age 25 s, then 7 s of silence
        self.assertEqual(self.starts(), [], "short of the limit")
        self.tick()
        self.assertEqual(self.starts(), ["start restart"])
        log = "\n".join(self.calls())
        self.assertIn("gives no frames", log)
        self.assertIn("waybeam.log: Segmentation fault", log)
        self.assertEqual(self.state()["frozen_restarts"], "1")
        self.assertEqual(self.state()["restarts"], "1")

    def test_the_first_frame_is_noted_once_with_the_uptime(self):
        self.running()
        self.uptime(23)
        self.venc("0.00")
        self.tick(2)
        self.assertFalse((self.root / "run/uhboot").exists(), "no frames yet")
        self.venc("29.97")
        self.tick()
        self.assertEqual((self.root / "run/uhboot").read_text(), "firstframe=23\n")
        self.uptime(500)
        self.tick(3)
        self.assertEqual((self.root / "run/uhboot").read_text(), "firstframe=23\n", "once per boot")

    def test_a_start_is_no_hang_and_a_blip_resets_the_count(self):
        self.running()
        self.venc("0.00")
        self.tick(20)  # young processes: no count yet
        self.assertEqual(self.starts(), [])
        self.tick(12)  # old enough now, silent a few seconds, short of the limit
        self.venc("30.00")  # frames came back: the silence count starts again
        self.tick()
        self.venc("0.00")
        self.tick(7)
        self.assertEqual(self.starts(), [])

    def test_nothing_during_an_update_or_by_hand(self):
        self.running()
        self.venc("0.00")
        self.tick(30)
        self.running("sysupgrade")
        self.tick(60)
        self.assertEqual(self.starts(), [])
        self.running("sysupgrade", on=False)
        (self.root / "run/uhwbwatch.off").touch()
        self.tick(60)
        self.assertEqual(self.starts(), [])

    def test_never_in_a_hurry_the_restarts_slow_down(self):
        self.running()
        self.venc("0.00")
        stamps = []
        for second in range(1, 700):
            before = len(self.starts())
            self.tick()
            if len(self.starts()) > before:
                stamps.append(second)
        gaps = [b - a for a, b in zip(stamps, stamps[1:])]
        self.assertGreaterEqual(min(gaps), 8, gaps)
        self.assertGreater(max(gaps), 100, "after three tries the pause is long")
        self.assertLessEqual(len(stamps), 8)


if __name__ == "__main__":
    unittest.main()
