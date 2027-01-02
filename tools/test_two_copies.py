"""uhupgrade, the boot loader's script and the guard in /init on a simulated camera (two_copies/): the real shell tool
under busybox, the real script under U-Boot's sandbox, a chip that is one file.

The power cut at every write is its own, longer run: python3 -m two_copies (see two_copies/powercut.py).

Needs Linux, gcc and UHILES_SANDBOX=<folder with u-boot, u-boot.dtb (uboot_sandbox/build.sh) and busybox/>; without it
everything here is skipped, unless UHILES_SANDBOX_REQUIRED=1 (CI)."""

import os
import shutil
import subprocess
import tempfile
import threading
import time
import unittest
from pathlib import Path

SANDBOX = os.environ.get("UHILES_SANDBOX", "")
if not SANDBOX and os.environ.get("UHILES_SANDBOX_REQUIRED") == "1":
    raise RuntimeError("UHILES_SANDBOX is not set")

if SANDBOX:
    import pty
    import sys

    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from two_copies.camera import (
        A_KERNEL,
        B_KERNEL,
        BLOCK,
        CHIP,
        COPY,
        ENV,
        GOOD,
        KEYS,
        OVERLAY,
        STOCK_ENV,
        TRIES,
        Image,
        Loader,
        heartbeat,
        make_env,
        msp_status,
        pack_fs,
        read_env,
    )
    from two_copies.powercut import Bench, build

MARKS = (4096, 8192, 12288)  # of uh_tries: one is programmed at every start on trial
KEPT = {"etc/uhyliant/wg.key": "the camera's own key\n"}


def forks() -> int:
    with open("/proc/stat") as stat:
        return next(int(line.split()[1]) for line in stat if line.startswith("processes "))


@unittest.skipUnless(SANDBOX, "UHILES_SANDBOX is not set")
class TwoCopies(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.where = Path(tempfile.mkdtemp(prefix="uhc-test-"))
        cls.addClassCleanup(shutil.rmtree, cls.where, True)
        home = Path(SANDBOX)
        cls.old = Image.make("2.1.48", knows=False)
        cls.first, cls.second = Image.make("2.1.49"), Image.make("2.1.50")
        images = [cls.old, cls.first, cls.second, Image.make("2.1.51")]
        loader = Loader(home / "u-boot", cls.where / "starts")
        cls.bench = Bench(loader, home / "busybox/busybox", *build(cls.where), images, cls.where)
        cls.third = images[3]
        cls.packages = {i.version: i.package(cls.where / f"{i.version}.tgz") for i in images}
        # One camera with 2.1.48, then the same one with two copies (2.1.49 runs in B, 2.1.48 is kept in A).
        camera = cls.bench.camera()
        camera.one_copy(cls.old, dict(KEPT, **{KEYS: "ssh-ed25519 the station\n"}))
        assert camera.run_up() == ["up:2.1.48"]
        cls.one = camera.chip.read_bytes()
        camera.tool("install", cls.packages["2.1.49"])
        assert camera.run_up() == ["up:2.1.48"] and "uhprobe=ok" in camera.args, camera.said
        cls.asked = camera.chip.read_bytes()
        camera.tool("install", cls.packages["2.1.49"])
        assert camera.run_up() == ["up:2.1.49"], camera.said
        camera.tool("install", cls.packages["2.1.50"])
        assert camera.run_up() == ["up:2.1.50"], camera.said
        cls.two = camera.chip.read_bytes()  # 2.1.50 in A (good), 2.1.49 in B (kept)
        camera.tool("install", cls.packages["2.1.49"], "older")
        cls.pending = camera.chip.read_bytes()  # 2.1.49 waits in B for its first trial start

    def camera(self, chip, up=True):
        camera = self.bench.camera()
        self.addCleanup(shutil.rmtree, camera.where, True)
        camera.chip.write_bytes(chip)
        if up:
            self.assertEqual(camera.power_on(), "up")
            camera.operations()
        return camera

    def refused(self, camera, code, *args):
        before = camera.chip.read_bytes()
        camera.operations()
        self.assertNotEqual(camera.tool(*args), 0)
        self.assertIn(f"uhu: error={code} ", camera.said)
        self.assertEqual(camera.chip.read_bytes(), before, "a refusal writes nothing")
        self.assertEqual(camera.operations(), [], "… and tries nothing")
        self.assertEqual(camera.events(), [], "… and restarts nothing")

    # ---- the loader's choice

    def test_every_number_of_used_tries(self):
        for used in range(4):
            with self.subTest(used=used):
                camera = self.camera(self.pending, up=False)
                for at in MARKS[:used]:
                    camera.write(TRIES + at, bytes(256))
                self.assertEqual(camera.power_on(), "up")
                self.assertEqual(camera.image.version, "2.1.49" if used < 3 else "2.1.50")
                self.assertEqual(camera.status()["state"], "trial" if used < 3 else "failed")

    def test_a_trial_copy_whose_kernel_is_damaged_never_runs(self):
        for at in (B_KERNEL, B_KERNEL + 64 + 1_000_000):
            with self.subTest(at=hex(at - B_KERNEL)):
                camera = self.camera(self.pending, up=False)
                camera.write(at, bytes(16))
                story = camera.run_up()
                self.assertEqual(story[-1], "up:2.1.50", story)
                self.assertLessEqual(len(story), 4)
                self.assertEqual(camera.settings()["etc/uhyliant/wg.key"], KEPT["etc/uhyliant/wg.key"])

    def test_the_good_copy_damaged_the_other_one_starts(self):
        camera = self.camera(self.two, up=False)
        camera.write(A_KERNEL + 64 + 5000, bytes(16))
        self.assertEqual(camera.run_up()[-1], "up:2.1.49")
        self.assertEqual(camera.settings()["etc/uhyliant/wg.key"], KEPT["etc/uhyliant/wg.key"])

    def test_sectors_that_say_nothing(self):
        import random

        noise = random.Random(5).randbytes(BLOCK)
        for name, at in (("uh_good", GOOD), ("uh_tries", TRIES), ("uh_copy", COPY)):
            for what, data in (("noise", noise), ("zeros", bytes(BLOCK)), ("blank", b"\xff" * BLOCK)):
                with self.subTest(sector=name, holds=what):
                    camera = self.camera(self.two, up=False)
                    camera.write(at, data)
                    story = camera.run_up()
                    self.assertTrue(story and story[-1] in ("up:2.1.50", "up:2.1.49"), story)
                    self.assertTrue(camera.saved, "its settings are on the chip")
                    self.assertEqual(camera.settings()["etc/uhyliant/wg.key"], KEPT["etc/uhyliant/wg.key"])
                    self.assertEqual(camera.status()["state"], "ok", "and the sector is whole again")

    def test_the_loader_s_settings_lost(self):
        for name, chip, runs in (("two copies", self.two, "2.1.50"), ("one copy", self.one, "2.1.48")):
            with self.subTest(name):
                camera = self.camera(chip, up=False)
                camera.write(ENV, b"\xff" * BLOCK)
                story = camera.run_up()
                self.assertEqual(story[-1], f"up:{runs}", story)
                self.assertEqual(camera.settings()["etc/uhyliant/wg.key"], KEPT["etc/uhyliant/wg.key"])

    # ---- who may have two copies

    def test_a_camera_that_cannot_loses_nothing(self):
        env = dict(STOCK_ENV)
        cases = {
            "a start command that writes its settings": dict(env, bootcmd=env["bootcmd"].replace("; bootm", "; saveenv; bootm")),
            "no memory address": dict(env, baseaddr="", bootcmd=env["bootcmd"].replace("${baseaddr}", "0x21000000")),
            "another first program": dict(env, bootargs=env["bootargs"].replace("init=/init", "init=/linuxrc")),
            "its loader could not": dict(env, uh_noab="1"),
        }
        for name, values in cases.items():
            with self.subTest(name):
                camera = self.camera(self.one, up=False)
                camera.write(ENV, make_env(values))
                self.assertEqual(camera.power_on(), "up")
                status = camera.status()
                self.assertEqual((status["layout"], status["able"]), ("one", "1"), status)
                self.assertTrue(status["why"])
                self.refused(camera, "cannot", "install", self.packages["2.1.49"])

    def test_a_loader_that_does_not_answer_is_asked_once(self):
        camera = self.camera(self.one)
        camera.tool("install", self.packages["2.1.49"])
        self.assertIn("done=probe", camera.said)
        self.assertEqual(camera.power_on(), "up")
        # The same start without its answer: another loader that does not know the words of the script.
        line = camera.root / "proc/cmdline"
        line.write_text(line.read_text().replace(" uhprobe=ok", ""))
        self.assertNotEqual(camera.tool("install", self.packages["2.1.49"]), 0)
        self.assertIn("error=cannot", camera.said)
        env = read_env(camera.read(ENV, BLOCK))
        self.assertEqual(env["bootcmd"], STOCK_ENV["bootcmd"], "its own start again")
        self.assertEqual(camera.run_up(), ["up:2.1.48"])
        self.refused(camera, "cannot", "install", self.packages["2.1.49"])

    # ---- refusals

    def note(self, camera, name, armed, at=5):
        (camera.root / "tmp" / name).write_text(f"at={at}\narmed={armed}\n")

    def test_never_while_armed(self):
        """uh.sh reads the notes, one file a station: one fresh «1» wins; without fresh 1 or 0 the last one known holds;
        «u» alone is no answer: the flight controller is asked. Where the armed ones are, it is silent here."""
        package = self.packages["2.1.51"]
        a, b, old_one = "uh_station.0123456789abcdef", "uh_station.fedcba", "uh_station"
        for name, notes, now, armed in (
            ("armed", [(a, "1", 5)], 10, True),
            ("a station up to 2.1.48", [(old_one, "1", 5)], 10, True),
            ("another station knows better", [(a, "0", 5), (b, "1", 5)], 10, True),
            ("the old file says another thing than a station's own", [(old_one, "0", 5), (a, "1", 5)], 10, True),
            ("fell silent in the air", [(a, "1", 5)], 900, True),
            ("in the air, then unknown", [(a, "1", 5), (b, "u", 895)], 900, True),
            ("landed", [(a, "1", 5), (b, "0", 895)], 900, False),
            ("unknown, and the controller says «not armed»", [(a, "u", 5)], 10, False),
            ("not a station's file", [("uh_station.new", "1", 5)], 10, False),
        ):
            with self.subTest(name):
                camera = self.camera(self.two)
                for old in (camera.root / "tmp").glob("uh_station*"):
                    old.unlink()
                for note in notes:
                    self.note(camera, *note)
                (camera.root / "proc/uptime").write_text(f"{now}.00 1\n")
                if armed:
                    camera.controller("MSP", b"")
                    self.refused(camera, "armed", "install", package)
                    self.refused(camera, "armed", "leave")
                else:
                    camera.tool("install", package)
                    self.assertIn("done=reboot", camera.said)

    def test_the_controller_s_own_not_armed_ends_an_old_armed(self):
        """The station went away in flight; the drone has landed since, and only the controller can say it."""
        a, package = "uh_station.0123456789abcdef", self.packages["2.1.51"]
        for name, notes, now, armed in (
            ("the station is gone", [(a, "1", 5)], 900, False),
            ("the station lost the controller", [(a, "1", 5), ("uh_station.fedcba", "u", 895)], 900, False),
            ("the station says it now", [(a, "1", 895)], 900, True),
        ):
            with self.subTest(name):
                camera = self.camera(self.two)
                self.grounds(camera, notes=notes, now=now)
                camera.controller("MSP", b"")
                self.refused(camera, "armed", "install", package)
                camera.controller("MSP", msp_status(True))
                self.refused(camera, "armed", "install", package)
                camera.controller("MSP", msp_status(False))
                if armed:
                    self.refused(camera, "armed", "install", package)
                else:
                    camera.tool("install", package)
                    self.assertIn("done=reboot", camera.said)

    def test_the_flight_controller_s_word_lost_in_the_air(self):
        """The same station said «armed», then only «unknown» in the same file: an update that waits goes on waiting."""
        camera = self.camera(self.two)
        camera.controller("MSP", b"")
        for old in (camera.root / "tmp").glob("uh_station*"):
            old.unlink()
        self.note(camera, "uh_station.0123456789abcdef", "1")
        self.refused(camera, "armed", "install", self.packages["2.1.51"])
        self.note(camera, "uh_station.0123456789abcdef", "u")
        self.refused(camera, "armed", "install", self.packages["2.1.51"])
        self.note(camera, "uh_station.0123456789abcdef", "0")
        self.refused(camera, "unknown", "install", self.packages["2.1.51"])
        camera.controller("MSP", msp_status(False))
        camera.tool("install", self.packages["2.1.51"])
        self.assertIn("done=reboot", camera.said)

    def test_a_station_s_not_armed_does_not_spare_the_question(self):
        """It may be a minute old: the station closed, then the drone was armed by its own radio."""
        a, package = "uh_station.0123456789abcdef", self.packages["2.1.51"]
        for name, wire, code in (("armed", msp_status(True), "armed"), ("silent", b"", "unknown")):
            with self.subTest(name):
                camera = self.camera(self.two)
                self.grounds(camera, notes=[(a, "0", 850)], now=900)
                camera.controller("MSP", wire)
                self.refused(camera, code, "install", package)
                self.refused(camera, code, "leave")
                camera = self.camera(self.pending)
                (camera.root / "tmp/uhboot").unlink()
                self.grounds(camera, notes=[(a, "0", 850)], now=900)
                camera.controller("MSP", wire)
                self.assertNotEqual(camera.tool("judge"), 0)
                self.assertEqual(camera.events(), [], "the end of a trial")

    def test_while_a_station_is_there_the_agent_s_word_is_waited_for(self):
        """The agent reads the same port for it. No word in ten seconds: nobody reads the port, it is asked."""
        for word, code in (("0", None), ("1", "armed"), (None, None)):
            with self.subTest(word):
                camera = self.camera(self.two)
                self.grounds(camera, now=100)
                (camera.root / "tmp/uhagent.heard").write_text("at=99\n")
                if word:
                    (camera.where / "on_sleep").write_text(
                        f'printf "armed={word}\\nat=%s\\nfly=0\\n" "$up" >"$UHU_ROOT/tmp/uhagent.armed"\n'
                    )
                camera.tool("install", self.packages["2.1.51"])
                self.assertIn(f"error={code}" if code else "done=reboot", camera.said)
                asked = b"$M<\x00ee" in (camera.root / "dev/ttyS3").read_bytes()
                self.assertEqual(asked, word is None)

    def grounds(self, camera, notes=(), fc=None, mark=False, now=10):
        """What the camera can know of the flight: the stations' notes, the agent's note of the controller, uhwg's mark."""
        for old in (camera.root / "tmp").glob("uh_station*"):
            old.unlink()
        for note in notes:
            self.note(camera, *note)
        word = camera.root / "tmp/uhagent.armed"
        word.unlink(missing_ok=True)
        if fc:
            word.write_text("".join(f"{k}={v}\n" for k, v in fc.items()))
        flying = camera.settings_live / "etc/uhyliant/flying"
        flying.unlink(missing_ok=True)
        if mark:
            flying.write_text("")
        (camera.root / "proc/uptime").write_text(f"{now}.00 1\n")

    def test_the_flight_controller_s_own_word(self):
        """The agent reads «armed» from the controller: it counts without any station (a drone flown by its own radio)."""
        package = self.packages["2.1.51"]
        a = "uh_station.0123456789abcdef"
        yes, no, unknown = ({"armed": word, "at": 9, "fly": 0} for word in "10u")
        for name, armed, how in (
            ("no station, armed", True, dict(fc=yes)),
            ("no station, not armed", False, dict(fc=no)),
            ("an old note of a station that is gone", False, dict(notes=[(a, "1", 5)], fc=dict(no, at=899), now=900)),
            ("a station that cannot tell", False, dict(notes=[(a, "u", 5)], fc=no)),
            ("a station says «not armed»", True, dict(notes=[(a, "0", 5)], fc=yes)),
            ("a station says «armed»", True, dict(notes=[(a, "1", 5)], fc=no)),
            ("cannot be asked, a pilot holds the controls", True, dict(fc=dict(unknown, fly=1))),
            ("the agent does not hear it: it is asked", False, dict(fc=unknown)),
            ("a word from long ago says nothing: it is asked", False, dict(fc=yes, now=900)),
            ("restarted in the air, nobody has said a word yet", True, dict(mark=True)),
            ("… a station that cannot tell", True, dict(mark=True, notes=[(a, "u", 5)])),
            ("… the controller says «not armed»", False, dict(mark=True, fc=no)),
            ("… a station says «not armed»", False, dict(mark=True, notes=[(a, "0", 5)])),
        ):
            with self.subTest(name):
                camera = self.camera(self.two)
                self.grounds(camera, **how)
                if armed:
                    camera.controller("MSP", b"")
                    self.refused(camera, "armed", "install", package)
                    self.refused(camera, "armed", "leave")
                else:
                    camera.tool("install", package)
                    self.assertIn("done=reboot", camera.said)

    def test_the_controller_said_armed_and_then_nothing(self):
        """The agent starts again in flight: a station's «not armed» from before the flight ends nothing."""
        camera, package = self.camera(self.two), self.packages["2.1.51"]
        a = "uh_station.0123456789abcdef"
        camera.controller("MSP", b"")
        self.grounds(camera, notes=[(a, "0", 15)], fc={"armed": 1, "at": 30}, now=30)
        self.refused(camera, "armed", "install", package)
        for now in (40, 900):
            self.grounds(camera, notes=[(a, "0", 15)], now=now)
            self.refused(camera, "armed", "install", package)
        self.grounds(camera, notes=[(a, "0", 890)], now=900)
        self.refused(camera, "unknown", "install", package)
        camera.controller("MSP", msp_status(False))
        camera.tool("install", package)
        self.assertIn("done=reboot", camera.said)

    def test_a_trial_with_no_station_never_restarts_in_the_air(self):
        """Nobody connected, the drone flown by its own radio: the limit of the trial waits for the landing."""
        for name, how in (
            ("the controller", dict(fc={"armed": 1, "at": 899, "fly": 0})),
            ("a pilot at the controls", dict(fc={"armed": "u", "at": 899, "fly": 1})),
            ("the mark", dict(mark=True)),
        ):
            with self.subTest(name):
                camera = self.camera(self.pending)
                camera.controller("")
                self.grounds(camera, now=900, **how)
                (camera.root / "tmp/uhagent.heard").unlink(missing_ok=True)
                self.assertNotEqual(camera.tool("judge"), 0)
                self.assertEqual((camera.events(), camera.operations()), ([], []))
                self.grounds(camera, fc={"armed": 0, "at": 899, "fly": 0}, now=900)
                camera.tool("judge")
                self.assertEqual(camera.events(), ["reboot"], "on the ground the limit holds")

    # ---- nobody knows whether it flies (review 2026-12-25, 2 and 3)

    SILENT = (
        ("the controller does not answer", "MSP", b""),
        ("noise on its wire", "MSP", b"$M>\x0b\x65" + bytes(12) + msp_status(False)[:-1] if SANDBOX else b""),
        ("MAVLink without a heartbeat", "MAVLink", b"\xfd\x01"),
        ("another program's heartbeat", "MAVLink", heartbeat(False, autopilot=8) if SANDBOX else b""),
    )
    MUTE = (("no controller", "", b""), ("CRSF: «armed» cannot be asked", "CRSF", b""))

    def test_an_update_asks_the_controller_itself(self):
        """No station reads it: the camera asks by itself. Its «armed» counts, its silence is never «not armed»."""
        package = self.packages["2.1.51"]
        a = "uh_station.0123456789abcdef"
        for name, protocol, wire, code in (
            ("MSP, not armed", "MSP", b"$X<junk" + msp_status(False), None),
            ("MSP, armed", "MSP", msp_status(True), "armed"),
            ("MSP, the last answer counts", "MSP", msp_status(False) + msp_status(True), "armed"),
            ("MAVLink, not armed", "MAVLink", b"\xfd\x09\x00" + heartbeat(False), None),
            ("MAVLink 1, not armed", "MAVLink", heartbeat(False, v2=False), None),
            ("MAVLink, armed", "MAVLink", heartbeat(True) + heartbeat(False, autopilot=8), "armed"),
            ("MAVLink 1, armed", "MAVLink", heartbeat(True, v2=False), "armed"),
            *((name, protocol, wire, "unknown") for name, protocol, wire in self.SILENT),
        ):
            for note in ([], [(a, "u", 5)]):
                with self.subTest(name, note=bool(note)):
                    camera = self.camera(self.two)
                    self.grounds(camera, notes=note)
                    camera.controller(protocol, wire)
                    if code:
                        self.refused(camera, code, "install", package, "ground")
                        self.refused(camera, code, "leave", "ground")
                        self.assertEqual((camera.root / "dev/ttyS3").read_bytes().startswith(wire), True)
                    else:
                        camera.tool("install", package)
                        self.assertIn("done=reboot", camera.said)

    def test_an_update_asks_a_controller_powered_after_the_start(self):
        """Its word counts also while a station is there that does not read it; its silence is as no controller."""
        package = self.packages["2.1.51"]
        a = "uh_station.0123456789abcdef"
        for name, protocol, armed, silent in (
            ("MSP", "MSP", msp_status(True), b""),
            ("MAVLink", "MAVLink", heartbeat(True), b""),
        ):
            for notes in ([], [(a, "u", 5)], [(a, "0", 5)]):
                with self.subTest(name, notes=notes):
                    camera = self.camera(self.two)
                    self.grounds(camera, notes=notes)
                    camera.controller(protocol, armed, late=True)
                    self.refused(camera, "armed", "install", package, "ground")
                    camera = self.camera(self.two)
                    self.grounds(camera, notes=notes)
                    camera.controller(protocol, silent, late=True)
                    camera.tool("install", package, "ground")
                    self.assertIn("done=reboot", camera.said)

    def test_without_a_controller_the_station_s_operator_answers(self):
        package = self.packages["2.1.51"]
        for name, protocol, wire in self.MUTE:
            with self.subTest(name):
                camera = self.camera(self.two)
                self.grounds(camera, notes=[("uh_station.0123456789abcdef", "u", 5)])
                camera.controller(protocol, wire)
                self.refused(camera, "unknown", "install", package)
                self.refused(camera, "unknown", "leave")
                self.assertEqual((camera.root / "dev/ttyS3").read_bytes(), b"", "nothing is written to that port")
                camera.tool("install", package, "ground")
                self.assertIn("done=reboot", camera.said)
        camera = self.camera(self.two)
        self.grounds(camera, notes=[("uh_station.0123456789abcdef", "1", 5)])
        camera.controller("")
        self.refused(camera, "armed", "install", package, "ground")

    def test_an_older_station_s_update_without_an_answer(self):
        """Up to 2.1.53 it cannot say the word, but its window has asked. That answers for a drone whose controller
        cannot be asked, never for one that was found and is silent now: the same rule as for `install`."""
        words = [f"--archive={self.packages['2.1.51']}", "--force_ver", "-z"]
        for name, protocol, wire in self.SILENT:
            for note in (("uh_station", "u", 5), ("uh_station", "0", 5)):
                with self.subTest(name, note=note[1]):
                    camera = self.camera(self.two)
                    self.grounds(camera, notes=[note], now=50)
                    camera.controller(protocol, wire)
                    self.refused(camera, "unknown", "sysupgrade", *words)
                    self.assertEqual(camera.events(), [])
        for name, protocol, wire in self.MUTE:
            with self.subTest(name):
                camera = self.camera(self.two)
                self.grounds(camera, notes=[("uh_station", "u", 5)])
                camera.controller(protocol, wire)
                camera.tool("sysupgrade", *words)
                self.assertIn("done=reboot", camera.said)
        camera = self.camera(self.two)
        self.grounds(camera, notes=[("uh_station", "u", 5)])
        camera.controller("MSP", msp_status(True))
        self.refused(camera, "armed", "sysupgrade", *words)

    def test_the_port_is_not_touched_while_a_pilot_holds_the_controls(self):
        """The controller said «not armed» and fell silent, the pilot's commands go on over the same port."""
        camera = self.camera(self.two)
        self.grounds(camera, now=100)
        camera.controller("MSP", b"")
        (camera.root / "tmp/uh.armed").write_text("0 98\n")
        now = (
            'printf "armed=u\\nat=%s\\nfly=1\\n" "$up" >"$UHU_ROOT/tmp/uhagent.armed"\n'
            'echo "at=$up" >"$UHU_ROOT/tmp/uhagent.heard"\n'
        )
        (camera.root / "tmp/uhagent.armed").write_text("armed=u\nat=100\nfly=1\n")
        (camera.root / "tmp/uhagent.heard").write_text("at=100\n")
        (camera.where / "on_sleep").write_text(now)
        self.assertNotEqual(camera.tool("install", self.packages["2.1.51"], "ground"), 0)
        self.assertIn("error=", camera.said)
        self.assertEqual((camera.root / "dev/ttyS3").read_bytes(), b"")

    def test_an_old_answer_in_the_port_does_not_count(self):
        """Nobody has read the port since the agent stopped: a «not armed» from before the take-off still lies in it."""
        for armed in (True, False):
            with self.subTest(armed=armed):
                camera = self.camera(self.two)
                self.grounds(camera)
                ours, theirs = pty.openpty()
                self.addCleanup(os.close, theirs)
                subprocess.run(["stty", "raw", "-echo"], stdin=theirs, check=True)
                port = camera.root / "dev/ttyS3"
                port.unlink()
                port.symlink_to(os.ttyname(theirs))
                os.write(ours, msp_status(not armed) * 20)

                def controller():
                    asked = b""
                    while True:
                        try:
                            asked += os.read(ours, 256)
                        except OSError:
                            return
                        while b"$M<\x00ee" in asked:
                            asked = asked.split(b"$M<\x00ee", 1)[1]
                            os.write(ours, msp_status(armed))

                threading.Thread(target=controller, daemon=True).start()
                camera.tool("install", self.packages["2.1.51"])
                self.assertIn("error=armed" if armed else "done=reboot", camera.said)

    def test_a_trial_never_ends_by_a_restart_when_nobody_knows(self):
        a = "uh_station.0123456789abcdef"
        for name, protocol, wire in (*self.SILENT, *self.MUTE):
            for note in ([], [(a, "u", 800)], [(a, "u", 890)], [(a, "0", 700)]):
                with self.subTest(name, note=note):
                    camera = self.camera(self.pending)
                    (camera.root / "tmp/uhboot").unlink()  # no video: it cannot be confirmed
                    camera.controller(protocol, wire)
                    for now in (900, 9000):
                        self.grounds(camera, notes=note, now=now)
                        self.assertNotEqual(camera.tool("judge"), 0)
                        self.assertEqual(camera.events(), [])
                        self.assertEqual({at // BLOCK * BLOCK for at, _ in camera.operations()}, {TRIES})
        for word, reads in (("the controller asked by the camera", []), ("a station's note", [(a, "0", 890)])):
            with self.subTest(word):
                camera = self.camera(self.pending)
                (camera.root / "tmp/uhboot").unlink()
                camera.controller(*(("MSP", msp_status(False)) if not reads else ("", b"")))
                self.grounds(camera, notes=reads, now=900)
                camera.tool("judge")
                self.assertEqual(camera.events(), ["reboot"], "on the ground the limit holds")

    def test_what_was_missing_comes_while_the_controller_is_asked(self):
        """The last look of a trial waits 10 s for the controller's word: the copy proved meanwhile is not given up."""
        for name, wire in (("silent", b""), ("not armed", msp_status(False))):
            with self.subTest(name):
                camera = self.camera(self.pending)
                boot = camera.root / "tmp/uhboot"
                boot.unlink()
                camera.controller("MSP", wire)
                self.grounds(camera, notes=[("uh_station.0123456789abcdef", "0", 895)], now=900)
                (camera.root / "tmp/uhagent.heard").write_text("at=899\n")
                (camera.where / "on_sleep").write_text('echo firstframe=12 >"$UHU_ROOT/tmp/uhboot"\n')
                self.assertNotEqual(camera.tool("judge"), 0)
                self.assertTrue(boot.exists(), "it has waited")
                self.assertEqual(camera.events(), [])
                self.assertEqual(camera.operations(), [], "the tries are left")
                camera.tool("judge")
                self.assertEqual(camera.status()["state"], "ok")

    def test_a_trial_that_cannot_end_by_a_restart_is_the_last_one(self):
        """No controller, or CRSF, and nobody there: no restart in doubt, but the very next power-on starts the good copy.
        A station that comes after all still makes the running copy the good one."""
        for name, protocol, wire in (*self.MUTE, self.SILENT[0]):
            for comes in (False, True):
                with self.subTest(name, comes=comes):
                    camera = self.camera(self.pending)
                    camera.controller(protocol, wire)
                    self.grounds(camera, now=900)
                    (camera.root / "tmp/uhagent.heard").unlink()
                    camera.env["UHU_LOOKS"] = "20"
                    camera.tool("watch")
                    self.assertEqual(camera.events(), [])
                    self.assertEqual([at for at, data in camera.operations() if data is None], [TRIES], "written once")
                    self.assertIn("station", (camera.settings_live / "etc/uhyliant/upgrade.why").read_text())
                    if comes:
                        up = int((camera.root / "proc/uptime").read_text().split(".")[0])
                        self.grounds(camera, notes=[("uh_station.0123456789abcdef", "0", up)], now=up)
                        (camera.root / "tmp/uhagent.heard").write_text(f"at={up}\n")
                        camera.tool("watch")
                    camera.store()
                    camera = self.camera(camera.chip.read_bytes(), up=False)
                    self.assertEqual(camera.run_up(), ["up:2.1.49" if comes else "up:2.1.50"])
                    self.assertEqual(camera.status()["state"], "ok" if comes else "failed")

    def test_the_judge_starts_almost_nothing_in_flight(self):
        """Armed soon after power-on: no flash is read and few processes start for the whole flight, on trial too."""
        for name, chip, now, most in (
            ("good copy, armed", self.two, 20, 8),
            ("trial, armed", self.pending, 20, 8),
            ("trial, armed after it had begun", self.pending, 700, 8),
            ("trial on the ground, not proved yet", self.pending, 100, 25),
        ):
            with self.subTest(name):
                counts = {}
                for looks in (10, 60):
                    for _ in range(3):
                        camera = self.camera(chip)
                        armed = "armed" in name
                        self.grounds(camera, now=now, fc={"armed": 1, "at": now, "fly": 0} if armed else None)
                        if not armed:
                            (camera.root / "tmp/uhboot").unlink()
                        reads = camera.where / "reads"
                        camera.env.update(UHU_LOOKS=str(looks), UHC_READS=str(reads))
                        # the clock goes on, the agent's word with it
                        (camera.where / "on_sleep").write_text(
                            'printf "armed=1\\nat=%s\\nfly=0\\n" "$up" >"$UHU_ROOT/tmp/uhagent.armed"\n' if armed else ""
                        )
                        before = forks()
                        camera.tool("watch", sleep=1)
                        counts[looks] = min(forks() - before, counts.get(looks, 10**9))
                        if armed:
                            self.assertFalse(reads.exists() and reads.read_text(), "the flash is not read")
                per_look = (counts[60] - counts[10]) / 50
                if per_look > most:  # the counter is the whole machine's: is it somebody else?
                    before = forks()
                    time.sleep(2)
                    if forks() - before > 10:
                        self.skipTest(f"{per_look:.1f} a look counted, but the machine is busy with something else")
                self.assertLessEqual(per_look, most)

    def test_the_end_of_a_trial_waits_for_the_landing(self):
        """Nobody but the camera asks the controller: «armed», later «not armed»."""
        camera = self.camera(self.pending)
        (camera.root / "tmp/uhboot").unlink()
        self.grounds(camera, now=900)
        camera.controller("MSP", msp_status(True))
        for now in (900, 2000):
            (camera.root / "proc/uptime").write_text(f"{now}.00 1\n")
            self.assertNotEqual(camera.tool("judge"), 0)
            self.assertEqual(camera.events(), [])
        camera.controller("MSP", msp_status(False))
        camera.tool("judge")
        self.assertEqual(camera.events(), ["reboot"])

    # ---- the take-off comes while it works (review 2026-12-25, 1 and 4)

    def at_write(self, camera, number, script):
        """`script` runs before the tool's write number `number` (its dd to a mtdblock)."""
        (camera.bin / "dd").rename(camera.bin / "dd.real")
        (camera.where / "on_write").write_text(script)
        (camera.bin / "dd").write_text(
            '#!/bin/sh\ncase "$*" in *of=*/mtdblock*)\n'
            'n=$(($(cat "$UHC/writes" 2>/dev/null || echo 0) + 1)); echo $n >"$UHC/writes"\n'
            f'[ $n != {number} ] || . "$UHC/on_write" ;;\nesac\n'
            f'exec "{camera.bin}/dd.real" "$@"\n'
        )
        (camera.bin / "dd").chmod(0o755)

    ARMED_NOW = (
        'printf "at=%s\\narmed=1\\n" "$(cut -d. -f1 "$UHU_ROOT/proc/uptime")" >"$UHU_ROOT/tmp/uh_station.0123456789abcdef"\n'
    )

    def test_a_take_off_stops_an_update_into_the_spare_copy(self):
        """It does not wait for the landing: nobody rests meanwhile, and the camera does not restart by itself then."""
        for number in (1, 2, 5, 12):
            with self.subTest(write=number):
                camera = self.camera(self.two)
                before = camera.read(A_KERNEL, B_KERNEL - A_KERNEL)
                self.at_write(camera, number, self.ARMED_NOW)
                self.assertNotEqual(camera.tool("install", self.packages["2.1.51"]), 0)
                self.assertIn("error=armed", camera.said)
                self.assertEqual(camera.events(), [])
                self.assertFalse((camera.root / "tmp/uhupgrade.lock").exists())
                self.assertEqual(int((camera.where / "writes").read_text()), number, "not one write after it")
                self.assertEqual(camera.read(A_KERNEL, B_KERNEL - A_KERNEL), before, "the running copy is as it was")
                self.assertNotIn(camera.status()["state"], ("trial", "ready"))
                # the next start is still the good copy's, and the next update works
                chip = camera.chip.read_bytes()
                self.assertEqual(self.camera(chip, up=False).run_up(), ["up:2.1.50"])
                camera = self.camera(chip)
                camera.tool("install", self.packages["2.1.51"])
                self.assertIn("done=reboot", camera.said)
                self.assertEqual(camera.run_up(), ["up:2.1.51"])

    def test_a_take_off_seen_only_by_the_controller_stops_the_trial_start(self):
        """Flown by its own radio while the copy was written: nobody notes it, the camera asks before the restart."""
        for name, wire, code in (("armed", msp_status(True), "armed"), ("silent", b"", "unknown")):
            with self.subTest(name):
                camera = self.camera(self.two)
                self.grounds(camera)
                (camera.where / "wire").write_bytes(wire)
                self.at_write(camera, 3, 'cat "$UHC/wire" >"$UHU_ROOT/dev/ttyS3"\n')
                camera.tool("install", self.packages["2.1.51"])
                self.assertIn(f"error={code}", camera.said)
                self.assertEqual(camera.events(), [])
                self.assertNotIn(camera.status()["state"], ("trial", "ready"))

    def test_a_take_off_right_after_the_trial_s_record(self):
        """The record is taken back: what was said («the camera stays on the copy that runs») is true at the next start."""
        camera = self.camera(self.two)
        self.at_write(camera, 0, "")
        camera.tool("install", self.packages["2.1.51"])
        last = int((camera.where / "writes").read_text())
        camera = self.camera(self.two)
        self.at_write(camera, last, self.ARMED_NOW)
        camera.tool("install", self.packages["2.1.51"])
        self.assertIn("error=armed", camera.said)
        self.assertEqual(camera.events(), [])
        self.assertEqual(camera.status()["state"], "ok")
        self.assertEqual(self.camera(camera.chip.read_bytes(), up=False).run_up(), ["up:2.1.50"])

    # Counts the looks at the landing while LOCK/held stands, and lands after 40 of them.
    LANDS_LATER = (
        '[ ! -e "$UHU_ROOT/tmp/uhupgrade.lock/held" ] || echo x >>"$UHC/held"\n'
        'if [ "$(wc -l <"$UHC/held" 2>/dev/null || echo 0)" -ge 40 ]; then\n'
        '\tprintf "at=%s\\narmed=0\\n" "$up" >"$UHU_ROOT/tmp/uh_station.0123456789abcdef"\n'
        '\tcat "$UHC/landed" >"$UHU_ROOT/dev/ttyS3"\nfi\n'
    )

    def test_the_way_back_to_one_copy_stops_too(self):
        for number in (1, 2, 3):
            with self.subTest(write=number):
                camera = self.camera(self.two)
                self.at_write(camera, number, self.ARMED_NOW)
                self.assertNotEqual(camera.tool("leave"), 0)
                self.assertIn("error=armed", camera.said)
                self.assertEqual(camera.events(), [])
                self.assertFalse((camera.root / "tmp/uhupgrade.lock").exists())
                camera = self.camera(camera.chip.read_bytes(), up=False)
                self.assertEqual(camera.run_up()[-1], "up:2.1.50")
                self.assertEqual(camera.status()["layout"], "ab")
                self.assertEqual(camera.settings()["etc/uhyliant/wg.key"], KEPT["etc/uhyliant/wg.key"])

    def test_the_way_back_to_one_copy_waits_when_all_is_written(self):
        """A take-off at its last write: the restart alone is left, it waits and lets the watchers work."""
        camera = self.camera(self.two)
        self.at_write(camera, 4, self.ARMED_NOW + ': >"$UHU_ROOT/dev/ttyS3"\n')
        (camera.where / "landed").write_bytes(msp_status(False))
        (camera.where / "on_sleep").write_text(self.LANDS_LATER)
        camera.tool("leave")
        self.assertIn("done=one-copy", camera.said)
        self.assertGreaterEqual(len((camera.where / "held").read_text().split()), 40)
        self.assertEqual(camera.events(), ["reboot"])

    def test_the_first_change_waits_for_the_landing_and_says_so(self):
        """The old settings part is written over: it can only wait. LOCK/held tells the watchers to go on working."""
        camera = self.camera(self.asked)
        self.at_write(camera, 4, self.ARMED_NOW + ': >"$UHU_ROOT/dev/ttyS3"\n')
        (camera.where / "landed").write_bytes(msp_status(False))
        (camera.where / "on_sleep").write_text(self.LANDS_LATER)
        camera.tool("install", self.packages["2.1.49"])
        self.assertIn("done=reboot", camera.said)
        self.assertGreaterEqual(len((camera.where / "held").read_text().split()), 40)
        self.assertFalse((camera.root / "tmp/uhupgrade.lock/held").exists())
        self.assertEqual(camera.run_up(), ["up:2.1.49"])
        self.assertEqual(camera.settings()["etc/uhyliant/wg.key"], KEPT["etc/uhyliant/wg.key"])

    def test_the_first_change_waits_for_a_controller_that_fell_silent(self):
        """Its last answer was before the change began. Silence is no landing: no restart; the power may go meanwhile."""
        camera = self.camera(self.asked)
        self.grounds(camera, now=100)
        (camera.where / "landed").write_bytes(msp_status(False))
        self.at_write(camera, 4, ': >"$UHU_ROOT/dev/ttyS3"\n')
        (camera.where / "on_sleep").write_text(
            '[ ! -e "$UHU_ROOT/tmp/uhupgrade.lock/held" ] || echo x >>"$UHC/held"\n'
            'if [ "$(wc -l <"$UHC/held" 2>/dev/null || echo 0)" = 40 ]; then\n'
            '\tcp "$UHC_CHIP" "$UHC/meanwhile"; cat "$UHC/landed" >"$UHU_ROOT/dev/ttyS3"\nfi\n'
        )
        camera.tool("install", self.packages["2.1.49"])
        self.assertIn("done=reboot", camera.said)
        self.assertGreaterEqual(len((camera.where / "held").read_text().split()), 40)
        self.assertEqual(camera.events(), ["reboot"])
        for chip in ((camera.where / "meanwhile").read_bytes(), camera.chip.read_bytes()):
            camera = self.camera(chip, up=False)
            self.assertEqual(camera.run_up(), ["up:2.1.49"])
            self.assertEqual(camera.settings()["etc/uhyliant/wg.key"], KEPT["etc/uhyliant/wg.key"])

    # ---- the settings packed with the first copy

    def changed(self, up=True):
        """A camera right after the change to two copies: 2.1.49 in B on trial, 2.1.48 in A with its packed settings."""
        camera = self.camera(self.asked)
        camera.tool("install", self.packages["2.1.49"])
        self.assertIn("done=reboot", camera.said)
        self.assertEqual(camera.power_on(), "up")
        camera.operations()
        return camera

    def packed(self, camera):
        return b"OPENIPC-OVL1" in camera.read(A_KERNEL, B_KERNEL - A_KERNEL)

    def test_the_packed_settings_are_made_unusable_after_the_trial(self):
        camera = self.changed()
        self.assertEqual(camera.tool("forget"), 5)
        self.assertTrue(self.packed(camera), "the trial needs the way back")
        self.assertEqual(camera.operations(), [])
        camera.watch()
        self.assertTrue(self.packed(camera), "nothing was asked for that would be done later")
        self.assertEqual(camera.tool("forget"), 0)
        self.assertFalse(self.packed(camera))
        old = camera.read(A_KERNEL, len(self.old.firmware))
        self.assertEqual(old, self.old.firmware[: len(old)], "the old image itself stays")
        self.assertEqual(camera.tool("forget"), 0)
        self.assertEqual(camera.run_up(), ["up:2.1.49"])
        self.assertEqual(camera.settings()["etc/uhyliant/wg.key"], KEPT["etc/uhyliant/wg.key"])
        chip = bytearray(camera.chip.read_bytes())
        chip[B_KERNEL : B_KERNEL + 64] = bytes(64)  # B does not start any more: the way back
        camera = self.camera(bytes(chip), up=False)
        self.assertEqual(camera.run_up()[-1], "up:2.1.48")
        self.assertNotIn(KEYS, camera.settings())

    TWO_KEYS = "ssh-ed25519 AAAAgone uh-1111111111\nssh-ed25519 AAAAstay uh-2222222222\n"

    def keys_tool(self, camera, *args):
        """The image's own uhkeys on this camera, with its own uhupgrade."""
        upgrade = camera.where / "uhupgrade"
        upgrade.write_text(f'#!/bin/sh\nexec {camera.busybox} sh {OVERLAY}/usr/bin/uhupgrade "$@"\n')
        upgrade.chmod(0o755)
        env = dict(camera.env, UH_ROOT=str(camera.root), UH_UPGRADE=str(upgrade))
        done = camera.run([camera.busybox, "sh", OVERLAY / "usr/bin/uhkeys", *args], env)
        camera.store()
        return done.returncode

    def test_a_removal_is_not_reported_done_during_a_trial(self):
        """The whole way, whichever image is left in the end."""
        settings = {KEYS: self.TWO_KEYS, "etc/dropbear/authorized_keys": self.TWO_KEYS}
        for good in (False, True):
            with self.subTest("the new image is good" if good else "the old image comes back"):
                camera = self.camera(self.asked)
                for name, text in settings.items():
                    path = camera.settings_live / name
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_text(text)
                camera.store()
                camera.tool("install", self.packages["2.1.49"])
                self.assertEqual((camera.power_on(), camera.image.version), ("up", "2.1.49"))
                self.assertEqual(self.keys_tool(camera, "remove", "uh-1111111111"), 5)
                self.assertEqual(sorted(camera.settings()["etc/dropbear/authorized_keys"].splitlines()), sorted(self.TWO_KEYS.splitlines()), "still held, and named")
                camera.station = good
                self.assertEqual(camera.run_up(6)[-1], "up:2.1.49" if good else "up:2.1.48")
                self.assertEqual(sorted(camera.settings()["etc/dropbear/authorized_keys"].splitlines()), sorted(self.TWO_KEYS.splitlines()))
                if good:
                    self.assertEqual(self.keys_tool(camera, "remove", "uh-1111111111"), 0)
                    self.assertFalse(self.packed(camera))
                    self.assertNotIn("uh-1111111111", camera.settings()["etc/dropbear/authorized_keys"])

    def test_a_list_with_a_key_less(self):
        """`uhkeys apply`, as a station writes the list: during the first trial, after it, with nothing dropped, in an update."""
        fewer = "ssh-ed25519 AAAAstay uh-2222222222\n"
        auth = "etc/dropbear/authorized_keys"

        def camera_on_trial():
            camera = self.camera(self.asked)
            for name in (KEYS, auth):
                path = camera.settings_live / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(self.TWO_KEYS)
            camera.store()
            camera.tool("install", self.packages["2.1.49"])
            self.assertEqual((camera.power_on(), camera.image.version), ("up", "2.1.49"))
            return camera

        for good in (False, True):
            with self.subTest("the new image is good" if good else "the old image comes back"):
                camera = camera_on_trial()
                self.assertEqual(self.keys_tool(camera, "apply"), 0, "nothing dropped")
                (camera.settings_live / KEYS).write_text(fewer)
                for _ in range(2):
                    self.assertEqual(self.keys_tool(camera, "apply"), 5)
                    self.assertEqual(sorted(camera.settings()[auth].splitlines()), sorted(self.TWO_KEYS.splitlines()))
                self.assertTrue(self.packed(camera))
                camera.station = good
                self.assertEqual(camera.run_up(6)[-1], "up:2.1.49" if good else "up:2.1.48")
                if good:
                    self.assertEqual(self.keys_tool(camera, "apply"), 0)
                    self.assertFalse(self.packed(camera))
        with self.subTest("after a confirmed change"):
            camera = camera_on_trial()
            camera.watch()
            self.assertEqual(self.keys_tool(camera, "apply"), 0)
            self.assertTrue(self.packed(camera), "nothing dropped: the way back keeps its settings")
            (camera.settings_live / KEYS).write_text(fewer)
            lock = camera.root / "tmp/uhupgrade.lock"
            lock.mkdir()
            (lock / "pid").write_text(str(os.getpid()))
            camera.env["UHU_LOCK"] = str(lock)
            self.assertEqual(self.keys_tool(camera, "apply"), 5)
            self.assertEqual(sorted(camera.settings()[auth].splitlines()), sorted(self.TWO_KEYS.splitlines()), "nobody goes")
            self.assertTrue(self.packed(camera))
            shutil.rmtree(lock)
            self.assertEqual(self.keys_tool(camera, "apply"), 0)
            self.assertEqual(camera.settings()[auth], fewer)
            self.assertFalse(self.packed(camera))

    def test_nothing_changes_the_settings_after_they_were_packed(self):
        """The settings part stops before it is packed. Whatever refuses after that gives it back."""
        camera = self.camera(self.asked)
        path = camera.bin / "gzip"
        path.write_text(
            '#!/bin/sh\n[ ! -e "$UHU_ROOT/tmp/uhu/blob.d" ] || grep jffs2 "$UHU_ROOT/proc/mounts" >>"$UHC/packed_when"\n'
            'exec "$UHC_BUSYBOX" gzip "$@"\n'
        )
        path.chmod(0o755)
        camera.tool("install", self.packages["2.1.49"])
        self.assertIn("done=reboot", camera.said)
        self.assertIn(" jffs2 ro", (camera.where / "packed_when").read_text())
        self.assertNotIn(" jffs2 rw", (camera.where / "packed_when").read_text())
        for name, program, code in (
            ("no room", "exit 1", "settings"),
            ("armed meanwhile", self.ARMED_NOW + 'exec "$UHC_BUSYBOX" gzip "$@"', "armed"),
            ("the controller fell silent", ': >"$UHU_ROOT/dev/ttyS3"; exec "$UHC_BUSYBOX" gzip "$@"', "unknown"),
        ):
            with self.subTest(name):
                camera = self.camera(self.asked)
                if code == "unknown":
                    self.grounds(camera)
                mounts = camera.root / "proc/mounts"
                path = camera.bin / "gzip"
                path.write_text(
                    f'#!/bin/sh\nif [ -e "$UHU_ROOT/tmp/uhu/blob.d" ]; then\n{program}\nfi\nexec "$UHC_BUSYBOX" gzip "$@"\n'
                )
                path.chmod(0o755)
                self.refused(camera, code, "install", self.packages["2.1.49"])
                self.assertIn(" jffs2 rw", mounts.read_text())

    # Everything the station can read in the state file, in its order.
    SAID = 'cat "$UHU_ROOT/tmp/uhupgrade.state" >>"$UHC/said"\n'

    def test_done_is_said_after_the_last_wait_for_the_landing(self):
        for name, chip, command, number in (
            ("first change", self.asked, ["install", self.packages["2.1.49"]], 4),
            ("one copy again", self.two, ["leave"], 4),
        ):
            with self.subTest(name):
                camera = self.camera(chip)
                self.at_write(camera, number, self.ARMED_NOW + ': >"$UHU_ROOT/dev/ttyS3"\n')
                (camera.where / "landed").write_bytes(msp_status(False))
                (camera.where / "on_sleep").write_text(
                    f'if [ -e "$UHU_ROOT/tmp/uhupgrade.lock/held" ]; then {self.SAID.strip()}; fi\n' + self.LANDS_LATER
                )
                camera.tool(*command)
                said = (camera.where / "said").read_text()
                self.assertIn("step=landing\npercent=0\n", said)
                self.assertNotIn("done=", said, "while it waits")
                self.assertEqual(camera.events(), ["reboot"])
                self.assertIn("done=", (camera.root / "tmp/uhupgrade.state").read_text())

    def test_the_packed_settings_in_flight_and_after_the_old_image_ran(self):
        camera = self.changed()
        camera.watch()
        at = camera.read(0, CHIP).index(b"OPENIPC-OVL1")
        self.note(camera, "uh_station", "1", at=int((camera.root / "proc/uptime").read_text().split(".")[0]))
        self.assertEqual(camera.tool("forget"), 0, "one or two blocks: in flight too")
        self.assertFalse(self.packed(camera))
        camera.write(at, pack_fs({KEYS: "old\n"}))  # its own file system there
        camera.write(at + 5 * BLOCK, b"node")
        self.assertEqual(camera.tool("forget"), 0)
        self.assertEqual(set(camera.read(at, B_KERNEL - at)), {0xFF})
        camera.env["UHC_BROKEN"] = str(at)
        camera.write(at, b"x")
        self.assertEqual(camera.tool("forget"), 1)
        camera = self.camera(self.two)
        self.assertEqual((camera.tool("forget"), camera.operations()), (0, []), "the first copy runs")

    def test_a_second_run_never_touches_the_first_one_s_files(self):
        """The first one waits for the landing or writes; the second one is refused, for whatever reason."""
        for chip, layout in ((self.two, "ab"), (self.one, "one")):
            for armed in "01":
                for command in (["install", self.packages["2.1.51"]], ["leave"], ["install", "/none"]):
                    with self.subTest(command[0], armed=armed, layout=layout):
                        camera = self.camera(chip)
                        self.note(camera, "uh_station.0123456789abcdef", armed)
                        lock, work = camera.root / "tmp/uhupgrade.lock", camera.root / "tmp/uhu"
                        lock.mkdir()
                        work.mkdir()
                        (lock / "pid").write_text(f"{os.getpid()}\n")
                        (work / "image").write_text("the first one's\n")
                        self.refused(camera, "busy", *command)
                        self.assertEqual((lock / "pid").read_text(), f"{os.getpid()}\n")
                        self.assertEqual((work / "image").read_text(), "the first one's\n")

    def test_the_lock_stands_until_the_camera_is_down(self):
        """«leave» has packed the settings and said «restart»: who asks `updating` still hears yes."""
        for command in (["install", self.packages["2.1.51"]], ["leave"]):
            with self.subTest(command[0]):
                camera = self.camera(self.two)
                # here `reboot` is as on the camera: it only asks, and the camera goes down later
                (camera.bin / "reboot").write_text('#!/bin/sh\necho reboot >>"$UHC/events"\n')
                (camera.where / "on_sleep").write_text(
                    '[ ! -f "$UHC/events" ] || ! kill -0 "$(cat "$UHU_ROOT/tmp/uhupgrade.lock/pid")" || : >"$UHC/held"\n'
                )
                camera.tool(*command)
                self.assertEqual(camera.events(), ["reboot"])
                self.assertTrue((camera.where / "held").exists(), camera.said)

    def test_packages_that_are_not_for_this_camera(self):
        def made(name, image, **how):
            return image.package(self.where / f"{name}.tgz", **how)

        big_kernel = Image.make("9.0.1", kernel=2 * 1024 * 1024 + 1)
        big_root = Image.make("9.0.2", rootfs=5 * 1024 * 1024 + 1)
        broken = self.where / "broken.tgz"
        broken.write_bytes(self.packages["2.1.51"].read_bytes()[:-200_000])
        camera = self.camera(self.two)
        for name, code, package in (
            ("no file", "package", self.where / "none.tgz"),
            ("cut in the transfer", "package", broken),
            ("another checksum", "package", made("sum", self.third, md5="0" * 32)),
            ("another chip", "chip", made("soc", self.third, soc="ssc338q")),
            ("another board with this chip", "board", made("board", self.third, platform="ssc30kq_other")),
            ("a package that does not name its board", "board", made("noboard", self.third, platform="")),
            ("an older image", "older", self.packages["2.1.49"]),
            ("a build without a version", "older", made("dev", Image.make("0.0.0-dev-1a2b3c"))),
            ("an image that knows one copy", "old-image", self.packages["2.1.48"]),
            ("a kernel larger than a copy", "too-big", made("kernel", big_kernel)),
            ("a system larger than a copy", "too-big", made("root", big_root)),
        ):
            with self.subTest(name):
                self.refused(camera, code, "install", package)

    def test_back_to_an_older_image_only_when_it_is_said(self):
        camera = self.camera(self.two)  # 2.1.50 runs
        camera.tool("install", self.packages["2.1.49"], "ground", "older")
        self.assertIn("done=reboot", camera.said)
        self.assertEqual(camera.run_up(), ["up:2.1.49"])
        for now, new, older in (("2.1.9", "2.1.10", False), ("2.2.0", "2.1.99", True), ("2.1.50", "2.1.50", False),
                                ("3.0.0", "2.9.9", True), ("2.1.50", "2.1.50-rc1", False)):  # fmt: skip
            with self.subTest(now=now, new=new):
                camera = self.camera(self.two)
                release = camera.root / "usr/lib/os-release"
                release.write_text(release.read_text().replace("2.1.50", now))
                package = Image.make(new).package(self.where / "numbers.tgz")
                if older:
                    self.refused(camera, "older", "install", package)
                else:
                    camera.tool("install", package)
                    self.assertIn("done=reboot", camera.said)

    def test_two_at_once_and_a_trial_that_runs(self):
        camera = self.camera(self.two)
        lock = camera.root / "tmp/uhupgrade.lock"
        lock.mkdir()
        (lock / "pid").write_text(f"{os.getpid()}\n")
        self.refused(camera, "busy", "install", self.packages["2.1.49"])
        camera = self.camera(self.pending)
        self.refused(camera, "trial", "install", self.packages["2.1.50"])
        self.refused(camera, "trial", "leave")

    # ---- a trial

    def test_a_trial_never_ends_by_a_restart_while_armed_or_unsure(self):
        for armed in "1u":
            with self.subTest(armed=armed):
                camera = self.camera(self.pending)
                camera.controller("")
                (camera.root / "tmp/uhboot").unlink()  # no video: it cannot be confirmed
                self.note(camera, "uh_station", armed, at=890)
                (camera.root / "proc/uptime").write_text("900.00 1\n")
                self.assertNotEqual(camera.tool("judge"), 0)
                self.assertEqual(camera.events(), [])
                written = {at // BLOCK * BLOCK for at, _ in camera.operations()}
                self.assertEqual(written, {TRIES} if armed == "u" else set(), "in flight nothing at all")
                self.note(camera, "uh_station", "0", at=890)
                camera.tool("judge")
                self.assertEqual(camera.events(), ["reboot"], "on the ground the limit holds")
                self.assertIn("video", (camera.settings_live / "etc/uhyliant/upgrade.why").read_text())

    def test_a_record_that_does_not_stick_is_not_written_for_ever(self):
        camera = self.camera(self.pending)
        camera.env["UHC_BROKEN"] = str(GOOD)
        camera.watch()  # ends
        erased = [at for at, data in camera.operations() if data is None and at == GOOD]
        self.assertLessEqual(len(erased), 9)
        self.assertEqual(camera.events(), [])

    def test_a_cut_while_old_tries_are_cleared_never_starts_the_refused_copy(self):
        """After a failed trial its three marks are used. An erase of uh_tries cut halfway gives the marks back and leaves
        the record: the loader tries that copy again, so by then it must not be a copy that starts."""
        camera = self.camera(self.pending, up=False)
        camera.station = False
        self.assertEqual(camera.run_up(6), ["up:2.1.49"] * 3 + ["up:2.1.50"])
        self.assertEqual(camera.status()["state"], "failed")
        camera.station = True
        chip = bytearray(camera.chip.read_bytes())
        camera.operations()
        camera.tool("install", self.packages["2.1.51"])
        self.assertIn("done=reboot", camera.said)
        cut = None
        for at, data in camera.operations():
            if at == TRIES and data is None and cut is None:
                cut = bytes(chip[:TRIES]) + b"\xff" * (BLOCK // 2) + bytes(chip[TRIES + BLOCK // 2 :])
            block = at // BLOCK * BLOCK
            if data is None:
                chip[block : block + BLOCK] = b"\xff" * BLOCK
            else:
                chip[at : at + len(data)] = data
        self.assertIsNotNone(cut, "the old tries are cleared")
        camera = self.camera(cut, up=False)
        self.assertEqual(camera.run_up()[-1], "up:2.1.50")

    # ---- back to one copy

    def test_the_judge_writes_nothing_while_the_camera_goes_back_to_one_copy(self):
        """E3822A, 2026-12-23: `leave` was asked for 60 s after the start and ended; until the camera was down the judge of
        that start took the cleared record of the good copy for one that a power cut had cleared, and wrote it again. The
        next start had one copy's settings of the loader and a record of two: it kept off the flash, without its keys."""
        camera = self.camera(self.two)
        camera.tool("leave")
        self.assertIn("done=one-copy", camera.said)
        self.assertEqual(camera.events(), ["reboot"])
        camera.operations()
        (camera.root / "proc/uptime").write_text("64.00 1\n")
        camera.tool("judge")
        self.assertEqual(camera.operations(), [], "nothing is written any more")
        self.assertEqual(camera.power_on(), "up")
        self.assertEqual(camera.status()["layout"], "one")
        self.assertEqual(camera.settings().get("etc/uhyliant/wg.key"), KEPT["etc/uhyliant/wg.key"])

    def test_a_kernel_size_written_for_a_smaller_kernel_does_not_cut_the_next_one(self):
        """The programmer wrote «kernsize» for the kernel of that day; two copies do not need it, one copy again does."""
        small = Image.make("2.1.47", knows=False, kernel=1_990_000)
        self.bench.images.append(small)
        self.addCleanup(self.bench.images.remove, small)
        camera = self.bench.camera()
        self.addCleanup(shutil.rmtree, camera.where, True)
        camera.one_copy(small, dict(KEPT, **{KEYS: "ssh-ed25519 the station\n"}), dict(STOCK_ENV, kernsize="0x1f0000"))
        self.assertEqual(camera.run_up(), ["up:2.1.47"])
        for package, runs in (("2.1.49", "2.1.47"), ("2.1.49", "2.1.49"), ("2.1.50", "2.1.50")):
            camera.tool("install", self.packages[package])
            self.assertEqual(camera.run_up(), [f"up:{runs}"], camera.said)
        camera.tool("leave")
        self.assertIn("done=one-copy", camera.said)
        self.assertEqual(camera.run_up(), ["up:2.1.50"])
        self.assertEqual(read_env(camera.read(ENV, BLOCK))["kernsize"], "0x200000")
        self.assertEqual(camera.settings()["etc/uhyliant/wg.key"], KEPT["etc/uhyliant/wg.key"])

    def test_an_image_of_two_copies_with_a_small_kernel_stays_the_only_one(self):
        """Its root file system lies behind its own kernel, not where a first copy has it: it would be no way back."""
        small = Image.make("2.1.47", kernel=1_990_000)
        self.bench.images.append(small)
        self.addCleanup(self.bench.images.remove, small)
        camera = self.bench.camera()
        self.addCleanup(shutil.rmtree, camera.where, True)
        camera.one_copy(small, dict(KEPT, **{KEYS: "ssh-ed25519 the station\n"}))
        self.assertEqual(camera.run_up(), ["up:2.1.47"])
        self.refused(camera, "cannot", "install", self.packages["2.1.49"])
        self.assertEqual(camera.status()["able"], "1")

    def test_settings_that_do_not_fit_the_memory_are_never_written(self):
        """A full /tmp cuts the packed settings: the change to two copies and the way back write nothing then."""
        for chip, command in ((self.asked, ["install", self.packages["2.1.49"]]), (self.two, ["leave"])):
            for name, program in (
                ("gzip", 'cat >/dev/null; printf cut; exit 1'),
                ("gzip", '"$UHC_BUSYBOX" gzip "$@" | head -c 200'),
                ("cat", 'case "$1" in *.tgz) "$UHC_BUSYBOX" head -c 100 "$1"; exit 1 ;; esac; exec "$UHC_BUSYBOX" cat "$@"'),
                ("cat", 'case "$1" in *.tgz) exec "$UHC_BUSYBOX" head -c 100 "$1" ;; esac; exec "$UHC_BUSYBOX" cat "$@"'),
            ):
                with self.subTest(command[0], program=program):
                    camera = self.camera(chip)
                    path = camera.bin / name
                    # only while the settings are packed (blob.d is there, or the archive): crc_le uses gzip too
                    path.write_text(
                        f'#!/bin/sh\nif [ -e "$UHU_ROOT/tmp/uhu/blob.d" ] || [ -e "$UHU_ROOT/tmp/uhu/blob.tgz" ]; then {program}; exit; fi\n'
                        f'exec "$UHC_BUSYBOX" {name} "$@"\n'
                    )
                    path.chmod(0o755)
                    self.refused(camera, "settings", *command)

    def test_one_copy_with_an_old_record_of_two_takes_its_settings(self):
        """The same camera one start later, or a change to two copies cut while uh_copy was written."""
        camera = self.camera(self.two)
        good = camera.read(GOOD, BLOCK)
        camera.tool("leave")
        camera.write(GOOD, good)
        self.assertEqual(camera.power_on(), "up")
        self.assertEqual(camera.settings().get("etc/uhyliant/wg.key"), KEPT["etc/uhyliant/wg.key"])

    def test_two_copies_without_both_of_the_loader_s_settings_are_left_alone(self):
        """The loader saves its built-in settings when it finds none. They ask for one copy, but nobody meant it: a mounted
        settings part would format copy B and the settings away."""
        chip = bytearray(self.two)
        for at in (ENV, COPY):
            chip[at : at + BLOCK] = b"\xff" * BLOCK
        camera = self.camera(bytes(chip), up=False)
        self.assertEqual(camera.power_on(), "up")
        self.assertNotIn("etc/uhyliant/wg.key", camera.settings())
        self.assertEqual(camera.operations(), [])
        self.assertEqual(camera.read(ENV + BLOCK, len(chip) - ENV - BLOCK), bytes(chip[ENV + BLOCK :]))

    # ---- an older station

    def test_an_older_station_s_sysupgrade(self):
        camera = self.camera(self.two)
        camera.tool("sysupgrade", f"--archive={self.packages['2.1.51']}", "-n", "--force_ver", "-z")
        self.assertIn("done=reboot", camera.said)
        self.assertTrue(all(at >= B_KERNEL for at, _ in camera.operations()), "the running copy is not touched")
        self.assertEqual(camera.run_up(), ["up:2.1.51"])
        self.assertEqual(camera.settings()["etc/uhyliant/wg.key"], KEPT["etc/uhyliant/wg.key"])

    def test_the_usb_bus_goes_quiet_before_the_change_restarts_the_camera(self):
        """`reboot -f` runs no stop scripts; a bus that never answers holds nothing up."""
        for name, script in (("quiet", 'echo "usb $1" >>"$UHC/events"\n'), ("stuck", "exec /bin/sleep 20\n")):
            with self.subTest(name):
                camera = self.camera(self.asked)
                scripts = camera.root / "etc/init.d"
                scripts.mkdir()
                (scripts / "S60uhuvc").write_text(script)
                camera.tool("install", self.packages["2.1.49"])
                self.assertIn("done=reboot", camera.said)
                self.assertEqual(camera.events(), ["usb", "stop", "reboot"] if name == "quiet" else ["reboot"])

    def test_after_a_change_to_two_copies_that_failed_the_old_firmware_updates_again(self):
        """2.1.48 comes back after three starts nobody confirmed; the next «Оновити» works without another question."""
        camera = self.camera(self.asked)
        camera.station = False
        camera.tool("install", self.packages["2.1.49"])
        story = camera.run_up(6)
        self.assertEqual(story[-1], "up:2.1.48", story)
        self.assertEqual(story[:3], ["up:2.1.49"] * 3)
        self.assertEqual(camera.settings()["etc/uhyliant/wg.key"], KEPT["etc/uhyliant/wg.key"])
        camera.station = True
        self.assertEqual(camera.power_on(), "up")
        self.assertEqual(camera.status()["able"], "0", camera.said)
        camera.tool("install", self.packages["2.1.49"])
        self.assertIn("done=reboot", camera.said)
        self.assertEqual(camera.run_up(), ["up:2.1.49"])
        self.assertEqual(camera.settings()["etc/uhyliant/wg.key"], KEPT["etc/uhyliant/wg.key"])


class Neighbours(unittest.TestCase):
    """Who restarts the camera or its programs waits while uhupgrade writes."""

    TOOLS = Path(__file__).resolve().parent
    OVERLAY = TOOLS.parent / "uhyliant/package/uhyliant-base/overlay"
    UH_SH = OVERLAY / "usr/share/uhyliant/uh.sh"

    def test_they_ask_whether_an_update_runs(self):
        for name in ("uhguard", "uhnetwatch", "uhwbwatch", "uhkeep", "uhwg"):
            text = (self.OVERLAY / "usr/bin" / name).read_text()
            self.assertIn("/usr/share/uhyliant/uh.sh", text, name)
            self.assertIn("updating", text, name)
            self.assertNotIn("updating()", text, f"{name}: uh.sh says it for all")

    @unittest.skipIf(os.name == "nt", "needs a shell")
    def test_updating_knows_the_lock_of_uhupgrade(self):
        with tempfile.TemporaryDirectory() as name:
            pid = Path(name) / "pid"
            gone = subprocess.Popen(["true"])
            gone.wait()
            for owner, runs in ((str(os.getpid()), True), (str(gone.pid), False), ("", False), ("x", False), (None, False)):
                pid.unlink(missing_ok=True)
                if owner is not None:
                    pid.write_text(owner + "\n")
                said = subprocess.run(["sh", "-c", f'. "{self.UH_SH}"; updating'], env=dict(os.environ, UHU_LOCK=name))
                self.assertEqual(said.returncode == 0, runs, owner)

    @unittest.skipIf(os.name == "nt", "needs a shell")
    def test_the_tool_parses_also_as_one_file(self):
        tool = self.OVERLAY / "usr/bin/uhupgrade"
        subprocess.run(["sh", "-n", tool], check=True)
        packed = subprocess.run(["sh", self.TOOLS / "one_file.sh", tool, self.UH_SH], check=True, capture_output=True).stdout
        self.assertTrue(packed.startswith(b"#!/bin/sh\n") and b"\narmed_now() {" in packed and b"\n. " not in packed)
        subprocess.run(["sh", "-n"], input=packed, check=True)


if __name__ == "__main__":
    unittest.main()
