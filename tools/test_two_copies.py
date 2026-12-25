"""uhupgrade, the boot loader's script and the guard in /init on a simulated camera (two_copies/): the real shell tool
under busybox, the real script under U-Boot's sandbox, a chip that is one file.

The power cut at every write is its own, longer run: python3 -m two_copies (see two_copies/powercut.py).

Needs Linux, gcc and UHILES_SANDBOX=<folder with u-boot, u-boot.dtb (uboot_sandbox/build.sh) and busybox/>; without it
everything here is skipped, unless UHILES_SANDBOX_REQUIRED=1 (CI)."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SANDBOX = os.environ.get("UHILES_SANDBOX", "")
if not SANDBOX and os.environ.get("UHILES_SANDBOX_REQUIRED") == "1":
    raise RuntimeError("UHILES_SANDBOX is not set")

if SANDBOX:
    import sys

    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from two_copies.camera import (
        A_KERNEL,
        B_KERNEL,
        BLOCK,
        COPY,
        ENV,
        GOOD,
        KEYS,
        STOCK_ENV,
        TRIES,
        Image,
        Loader,
        make_env,
        read_env,
    )
    from two_copies.powercut import Bench, build

MARKS = (4096, 8192, 12288)  # of uh_tries: one is programmed at every start on trial
KEPT = {"etc/uhyliant/wg.key": "the camera's own key\n"}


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
        camera.tool("install", cls.packages["2.1.49"])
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
        «u» alone does not stop a wish to update."""
        package = self.packages["2.1.49"]
        a, b, old_one = "uh_station.0123456789abcdef", "uh_station.fedcba", "uh_station"
        for name, notes, now, armed in (
            ("armed", [(a, "1", 5)], 10, True),
            ("a station up to 2.1.48", [(old_one, "1", 5)], 10, True),
            ("another station knows better", [(a, "0", 5), (b, "1", 5)], 10, True),
            ("the old file says another thing than a station's own", [(old_one, "0", 5), (a, "1", 5)], 10, True),
            ("fell silent in the air", [(a, "1", 5)], 900, True),
            ("in the air, then unknown", [(a, "1", 5), (b, "u", 895)], 900, True),
            ("landed", [(a, "1", 5), (b, "0", 895)], 900, False),
            ("unknown", [(a, "u", 5)], 10, False),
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
                    self.refused(camera, "armed", "install", package)
                    self.refused(camera, "armed", "leave")
                else:
                    camera.tool("install", package)
                    self.assertIn("done=reboot", camera.said)

    def test_the_flight_controller_s_word_lost_in_the_air(self):
        """The same station said «armed», then only «unknown» in the same file: an update that waits goes on waiting."""
        camera = self.camera(self.two)
        for old in (camera.root / "tmp").glob("uh_station*"):
            old.unlink()
        self.note(camera, "uh_station.0123456789abcdef", "1")
        self.refused(camera, "armed", "install", self.packages["2.1.49"])
        self.note(camera, "uh_station.0123456789abcdef", "u")
        self.refused(camera, "armed", "install", self.packages["2.1.49"])
        self.note(camera, "uh_station.0123456789abcdef", "0")
        camera.tool("install", self.packages["2.1.49"])
        self.assertIn("done=reboot", camera.said)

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
        package = self.packages["2.1.49"]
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
            ("cannot be asked, nobody does", False, dict(fc=unknown)),
            ("a word from long ago says nothing", False, dict(fc=yes, now=900)),
            ("restarted in the air, nobody has said a word yet", True, dict(mark=True)),
            ("… a station that cannot tell", True, dict(mark=True, notes=[(a, "u", 5)])),
            ("… the controller says «not armed»", False, dict(mark=True, fc=no)),
            ("… a station says «not armed»", False, dict(mark=True, notes=[(a, "0", 5)])),
        ):
            with self.subTest(name):
                camera = self.camera(self.two)
                self.grounds(camera, **how)
                if armed:
                    self.refused(camera, "armed", "install", package)
                    self.refused(camera, "armed", "leave")
                else:
                    camera.tool("install", package)
                    self.assertIn("done=reboot", camera.said)

    def test_the_controller_said_armed_and_then_nothing(self):
        """The agent starts again in flight: a station's «not armed» from before the flight ends nothing."""
        camera, package = self.camera(self.two), self.packages["2.1.49"]
        a = "uh_station.0123456789abcdef"
        self.grounds(camera, notes=[(a, "0", 15)], fc={"armed": 1, "at": 30}, now=30)
        self.refused(camera, "armed", "install", package)
        for now in (40, 900):
            self.grounds(camera, notes=[(a, "0", 15)], now=now)
            self.refused(camera, "armed", "install", package)
        self.grounds(camera, notes=[(a, "0", 890)], now=900)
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
                self.grounds(camera, now=900, **how)
                (camera.root / "tmp/uhagent.heard").unlink(missing_ok=True)
                self.assertNotEqual(camera.tool("judge"), 0)
                self.assertEqual((camera.events(), camera.operations()), ([], []))
                self.grounds(camera, fc={"armed": 0, "at": 899, "fly": 0}, now=900)
                camera.tool("judge")
                self.assertEqual(camera.events(), ["reboot"], "on the ground the limit holds")

    def test_the_lock_stands_until_the_camera_is_down(self):
        """«leave» has packed the settings and said «restart»: who asks `updating` still hears yes."""
        for command in (["install", self.packages["2.1.49"]], ["leave"]):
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
        broken.write_bytes(self.packages["2.1.49"].read_bytes()[:-200_000])
        camera = self.camera(self.two)
        for name, code, package in (
            ("no file", "package", self.where / "none.tgz"),
            ("cut in the transfer", "package", broken),
            ("another checksum", "package", made("sum", self.first, md5="0" * 32)),
            ("another chip", "chip", made("soc", self.first, soc="ssc338q")),
            ("an image that knows one copy", "old-image", self.packages["2.1.48"]),
            ("a kernel larger than a copy", "too-big", made("kernel", big_kernel)),
            ("a system larger than a copy", "too-big", made("root", big_root)),
        ):
            with self.subTest(name):
                self.refused(camera, code, "install", package)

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
                (camera.root / "tmp/uhboot").unlink()  # no video: it cannot be confirmed
                self.note(camera, "uh_station", armed, at=890)
                (camera.root / "proc/uptime").write_text("900.00 1\n")
                self.assertNotEqual(camera.tool("judge"), 0)
                self.assertEqual((camera.events(), camera.operations()), ([], []))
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
        camera.tool("sysupgrade", f"--archive={self.packages['2.1.49']}", "-n", "--force_ver", "-z")
        self.assertIn("done=reboot", camera.said)
        self.assertTrue(all(at >= B_KERNEL for at, _ in camera.operations()), "the running copy is not touched")
        self.assertEqual(camera.run_up(), ["up:2.1.49"])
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
