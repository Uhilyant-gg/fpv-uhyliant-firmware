"""uhwbwatch (the video service started again when it dies) with stand-in camera commands."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from two_copies.camera import msp_status  # noqa: E402

BIN = Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay/usr/bin"

os.environ["UH_LIB"] = str(Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay/usr/share/uhyliant/uh.sh")
# Stand-ins: each records its call in $UHT/calls and answers from files under $UHT.
STANDINS = {
    "logger": 'echo "logger $*" >>"$UHT/calls"\n',
    "uhplanned": 'echo "uhplanned $*" >>"$UHT/calls"\n',
    "reboot": 'echo "reboot $*" >>"$UHT/calls"\n',
    "sleep": "exit 0\n",
    "sync": "exit 0\n",
    "pidof": 'for n in "$@"; do [ -f "$UHT/run_$n" ] && { echo 1; exit 0; }; done\nexit 1\n',
    "S95waybeam": 'echo "start $*" >>"$UHT/calls"\n[ -f "$UHT/starts_ok" ] && : >"$UHT/run_waybeam"\nexit 0\n',
}


@unittest.skipUnless(shutil.which("sh"), "needs sh")
class UhwbwatchTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhwb-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        for sub in ("bin", "run", "etc"):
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
            DEV=str(self.root / "dev"),
            UHWB_RUN=str(self.root / "run"),
            UHWB_DIR=str(self.root / "etc"),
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

    def test_no_frames_nothing_during_an_update_or_by_hand(self):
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

    # --- the video service cannot start at all: one planned restart of the camera ---

    def sick(self, start, seconds, armed=0, note="uh_station", fresh=True):
        """No video for so many seconds, a look every 5 s of the camera's clock."""
        for now in range(start, start + seconds, 5):
            self.uptime(now)
            if armed is not None:
                at = now - 3 if fresh else start - 500
                (self.root / "run" / note).write_text(f"at={at}\narmed={armed}\nstation=x\n")
            self.tick()

    def planned(self):
        # without the forced «reboot -f» 90 s later: the stand-in for sleep does not wait
        return [c for c in self.calls() if c.startswith(("uhplanned", "reboot")) and c != "reboot -f"]

    def test_no_start_for_3_min_on_the_ground_restarts_the_camera_once_with_the_reason(self):
        self.sick(1000, 170)
        self.assertEqual(self.planned(), [])
        self.sick(1170, 300)
        planned = self.planned()
        self.assertTrue(planned[0].startswith("uhplanned video "), planned)
        self.assertEqual(planned[1], "reboot ")
        self.assertEqual(len([c for c in planned if c.startswith("uhplanned")]), 1)
        self.assertIn("waybeam.log: Segmentation fault", "\n".join(self.calls()))

    def test_a_running_encoder_without_frames_counts_too(self):
        self.running()
        self.venc("0.00")
        self.sick(1000, 400)
        self.assertEqual(len(self.planned()), 2)

    def test_a_service_that_dies_again_and_again_counts_too(self):
        for now in range(1000, 1300, 5):
            self.running(on=now % 10 == 0)
            self.sick(now, 5)
        self.assertGreaterEqual(len(self.planned()), 2)

    def test_never_unless_the_ground_is_known(self):
        self.sick(1000, 400, armed=None)
        self.sick(2000, 400, armed="u")
        self.sick(3000, 400, armed=1)
        self.sick(4000, 400, armed=0, fresh=False)
        self.assertEqual(self.planned(), [])
        (self.root / "run/uh_station.0a1b2c3d").write_text("at=9000\narmed=0\n")
        for now in range(5000, 5400, 5):  # another station does not know: not either
            (self.root / "run/uh_station.0a1b2c3d").write_text(f"at={now}\narmed=u\n")
            self.sick(now, 5)
        self.assertEqual(self.planned(), [])

    def port(self, protocol, wire=b""):
        """The controller this start found and what its port holds: a file, so the answer is there at every look."""
        (self.root / "dev").mkdir(exist_ok=True)
        (self.root / "dev/ttyS3").write_bytes(wire)
        found = f"status=found\nport=/dev/ttyS3\nbaud=115200\nprotocol={protocol}\n"
        (self.root / "run/uhfc.state").write_text(found if protocol else "status=none\n")

    def asked(self):
        return (self.root / "dev/ttyS3").read_bytes().count(b"$M<\x00ee")

    def test_the_controller_is_asked_before_the_restart(self):
        """The station's «not armed» is up to a minute old and the agent does not hear the controller."""
        for start, seconds, wire in ((1000, 195, msp_status(True)), (1195, 5, b"")):
            (self.root / "run/uh.armed").unlink(missing_ok=True)
            self.port("MSP", wire)
            self.sick(start, seconds)
            self.assertEqual(self.planned(), [], wire)
            self.assertGreater(self.asked(), 0)
        self.port("MSP", msp_status(False))
        self.sick(1200, 5)
        self.assertEqual(len(self.planned()), 2)

    def test_not_asked_while_a_station_is_there(self):
        """The agent reads the same port for it: neither takes the other's answers."""
        self.port("MSP", msp_status(False))
        for now in range(1000, 1400, 5):
            (self.root / "run/uhagent.heard").write_text(f"at={now}\n")
            self.sick(now, 5)
        self.assertEqual((self.planned(), self.asked()), ([], 0))
        (self.root / "run/uhagent.armed").write_text("armed=0\nat=1400\nfly=0\n")
        self.sick(1400, 5)
        self.assertEqual((len(self.planned()), self.asked()), (2, 0), "the agent's own word")

    def test_never_when_the_controller_says_armed(self):
        """The station's «not armed» is still fresh, the controller's own «armed» came after it."""
        for now in range(1000, 1400, 5):
            (self.root / "run/uhagent.armed").write_text(f"armed=1\nat={now}\nfly=0\n")
            self.sick(now, 5)
        self.assertEqual(self.planned(), [])

    def update_waits(self, held=True):
        """uhupgrade's lock; held = it only waits for the landing."""
        lock = self.root / "upg.lock"
        lock.mkdir(exist_ok=True)
        (lock / "pid").write_text(f"{os.getpid()}\n")
        if held:
            (lock / "held").write_text("")
        patched = mock.patch.dict(os.environ, UHU_LOCK=str(lock))
        patched.start()
        self.addCleanup(patched.stop)

    def test_an_update_that_waits_for_the_landing(self):
        """The video is still started again; the camera is not restarted under the update."""
        self.update_waits()
        self.sick(1000, 400)
        self.assertIn("start start", self.calls())
        self.assertEqual(self.planned(), [])

    def test_at_most_one_an_hour(self):
        self.sick(1000, 400)
        self.assertEqual(len(self.planned()), 2)
        (self.root / "calls").unlink()
        for old in (self.root / "run").iterdir():
            old.unlink()  # the next boot
        self.sick(60, 600)
        self.assertEqual(self.planned(), [], "it did not help: not again and again")
        self.sick(3600, 30)
        self.assertEqual(len(self.planned()), 2)

    def test_no_room_to_note_it_means_no_restart(self):
        (self.root / "etc/video.restart.new").symlink_to("/dev/full")
        for now in range(1000, 1400, 5):
            (self.root / "etc/video.restart.new").unlink(missing_ok=True)
            (self.root / "etc/video.restart.new").symlink_to("/dev/full")
            self.sick(now, 5)
        self.assertEqual(self.planned(), [], "else it could restart for ever")

    def test_a_flowing_video_is_no_reason(self):
        self.running()
        self.venc("30.00")
        self.sick(1000, 500)
        self.venc(None)  # the frames cannot be read: no judgement
        self.sick(1500, 500)
        self.assertEqual(self.planned(), [])

    def test_the_log_of_the_video_service_does_not_grow_for_ever(self):
        """Audit 2.1.48 W15: /tmp is RAM."""
        self.running()
        self.venc("30.00")
        log = self.root / "waybeam.log"
        log.write_text("noise\n" * 60000 + "the last line\n")
        self.tick(61)
        self.assertLess(log.stat().st_size, 1000)
        self.assertTrue((self.root / "waybeam.log.old").read_text().endswith("the last line\n"))
        self.assertLess((self.root / "waybeam.log.old").stat().st_size, 70000)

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
