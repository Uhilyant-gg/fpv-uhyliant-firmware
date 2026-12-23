"""uhusb: a USB camera the kernel cannot reach after the camera's restart (bench 2.1.48 bug 2: «device descriptor
read/64, error -71» until the drone's power was cut), and S60uhuvc leaving the bus tidy before a restart."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

OVERLAY = Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay"
UHUSB = OVERLAY / "usr/bin/uhusb"
S60 = OVERLAY / "etc/init.d/S60uhuvc"
DEV = "soc:Sstar-ehci-1"
FAILED = """usb 1-1: new high-speed USB device number {n} using Sstar-ehci-1
usb 1-1: device descriptor read/64, error -71
usb usb1-port1: unable to enumerate USB device
"""


@unittest.skipUnless(shutil.which("sh"), "needs sh")
class Usb(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhu-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        (self.root / "bin").mkdir()
        for name, text in {
            "logger": 'echo "logger $*" >>"$UHT/calls"\n',
            "uhu-sleep": 'echo "sleep $*" >>"$UHT/calls"\n',
            "modprobe": 'echo "modprobe $*" >>"$UHT/calls"\n',
            "killall": 'echo "killall $*" >>"$UHT/calls"\n',
            "start-stop-daemon": 'echo "start $*" >>"$UHT/calls"\n',
            "dmesg": 'cat "$UHT/dmesg"\n',
            # the port's power: «no switch» (3) unless the test's hub has one
            "uhuvchold": 'echo "uhuvchold $*" >>"$UHT/calls"\n[ -e "$UHT/switch" ] || exit 3\n',
        }.items():
            path = self.root / "bin" / name
            path.write_text("#!/bin/sh\n" + text, newline="\n")
            path.chmod(0o755)
        self.driver = self.root / "sys/bus/platform/drivers/Sstar-ehci-1"
        self.driver.mkdir(parents=True)
        (self.root / "sys/bus/platform/devices" / DEV.replace(":", "_")).mkdir(parents=True)
        self.devices = self.root / "sys/bus/usb/devices"
        (self.devices / "usb1").mkdir(parents=True)
        (self.root / "uptime").write_text("100.5 50.1\n")
        self.bound(True)
        self.kernel(FAILED.format(n=5))
        self.station(armed=0)

    # Windows cannot name a folder with «:»; the script takes the controller's name from the environment there.
    def bound(self, yes):
        path = self.driver / DEV.replace(":", "_")
        path.mkdir(exist_ok=True) if yes else path.rmdir()

    def kernel(self, text):
        (self.root / "dmesg").write_text("usb usb1: New USB device found, idVendor=1d6b, idProduct=0002\n" + text, newline="\n")

    def station(self, armed, at=95, name="uh_station"):
        (self.root / name).write_text(f"at={at}\narmed={armed}\nstation=192.0.2.10\n", newline="\n")

    def camera(self, there):
        path = self.devices / "1-1"
        if there:
            path.mkdir()
            (path / "idVendor").write_text("32c9\n")
            (path / "authorized").write_text("1\n")
            (path / "busnum").write_text("1\n")
            (self.devices / "usb1/devnum").write_text("1\n")
        else:
            shutil.rmtree(path)

    def run_sh(self, script, *args):
        env = dict(
            os.environ,
            UHT=self.root.as_posix(),
            PATH=f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}",
            UHU_SYS=(self.root / "sys").as_posix(),
            UHU_HCD=DEV.replace(":", "_"),
            UHU_NOTE=(self.root / "uh_station").as_posix(),
            UHU_UPTIME=(self.root / "uptime").as_posix(),
            UHU_STATE=(self.root / "uhusb").as_posix(),
            UHU_SLEEP="uhu-sleep",
            UHU_DEAD=(self.root / "uhpip.dead").as_posix(),
            UH_LIB=(OVERLAY / "usr/share/uhyliant/uh.sh").as_posix(),
        )
        done = subprocess.run(["sh", script.as_posix(), *args], env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(done.returncode, 0, done.stderr)

    def tick(self, times=1):
        for _ in range(times):
            self.run_sh(UHUSB, "tick")

    def calls(self):
        path = self.root / "calls"
        return path.read_text() if path.exists() else ""

    def state(self):
        path = self.root / "uhusb"
        return path.read_text() if path.exists() else ""

    def resets(self):
        return self.calls().count("USB port started again")

    def test_a_camera_the_kernel_gave_up_on_gets_its_port_started_again(self):
        self.tick()
        self.assertEqual(self.resets(), 0, "the kernel may still be trying")
        self.assertIn("state=stuck", self.state())
        self.tick()
        self.assertEqual(self.resets(), 1)
        self.assertEqual((self.driver / "unbind").read_text().strip(), DEV.replace(":", "_"))
        self.assertEqual((self.driver / "bind").read_text().strip(), DEV.replace(":", "_"))
        self.camera(True)
        self.kernel(FAILED.format(n=5) + "usb 1-1: New USB device found, idVendor=32c9, idProduct=2004\n")
        self.tick()
        self.assertIn("state=ok", self.state())
        self.assertIn("back after 1", self.calls())
        self.tick(5)
        self.assertEqual(self.resets(), 1)

    def test_the_bus_is_quiet_longer_each_time_and_it_never_ends_in_a_storm(self):
        for n in range(6, 30):  # 5 looks (25 s) each: ten minutes
            self.kernel(FAILED.format(n=n))
            self.tick(5)
        pauses = [int(line.split()[1]) for line in self.calls().splitlines() if line.startswith("sleep")]
        self.assertEqual(pauses[:4], [3, 10, 30, 60])
        self.assertLessEqual(self.resets(), 12)
        self.assertGreaterEqual(self.resets(), 6)

    def test_never_while_armed_or_not_known(self):
        for armed, at in ((1, 95), ("u", 95), (0, 10)):
            self.station(armed, at)
            self.tick(4)
            self.assertEqual(self.resets(), 0, (armed, at))
            self.assertIn("state=waiting", self.state())
        (self.root / "uh_station").unlink()
        self.tick(4)
        self.assertEqual(self.resets(), 0)
        self.assertFalse((self.driver / "unbind").exists())

    def test_every_station_must_agree(self):
        (self.root / "uptime").write_text("200.5 50.1\n")
        self.station(0, at=195)
        for armed, at in ((1, 195), (1, 145), ("u", 195)):
            self.station(armed, at, "uh_station.0123abcd")
            self.tick(2)
            self.assertEqual(self.resets(), 0, (armed, at))
        self.station(1, 20, "uh_station.0123abcd")  # that station left long ago
        self.tick()
        self.assertEqual(self.resets(), 1)

    def test_a_station_with_its_own_note_is_enough(self):
        (self.root / "uh_station").unlink()
        self.station(0, name="uh_station.0123abcd")
        self.tick(2)
        self.assertEqual(self.resets(), 1)

    def test_nothing_plugged_in_or_unplugged_is_left_alone(self):
        self.kernel("")
        self.tick(4)
        self.kernel(FAILED.format(n=5) + "usb 1-1: New USB device found, idVendor=32c9\nusb 1-1: USB disconnect, device number 6\n")
        self.tick(4)
        self.assertEqual(self.resets(), 0)
        self.assertEqual(self.state(), "")

    def test_a_working_camera_is_never_touched(self):
        self.camera(True)
        self.tick(4)
        self.assertEqual(self.resets(), 0)
        self.assertFalse((self.driver / "unbind").exists())

    def test_a_port_left_off_is_started(self):
        self.tick(2)
        self.bound(False)  # the last start did not take
        (self.driver / "unbind").unlink()
        self.kernel(FAILED.format(n=6))
        self.tick(4)
        self.assertFalse((self.driver / "unbind").exists())
        self.assertGreaterEqual(self.resets(), 2)

    def test_before_a_restart_the_bus_goes_quiet_and_nothing_is_said_to_the_camera(self):
        # bench 2.1.49: told to stop (2.1.49: «authorized 0») the thermal camera never woke; now only the bus goes quiet,
        # while uhuvchold still holds the stream, and the keeper goes last
        self.camera(True)
        self.run_sh(S60, "stop")
        self.assertEqual((self.devices / "1-1/authorized").read_text().strip(), "1")
        self.assertEqual((self.driver / "unbind").read_text().strip(), DEV.replace(":", "_"))
        calls = self.calls()
        self.assertIn("killall uhusb", calls)
        self.assertLess(calls.index("killall uhusb"), calls.index("killall uhuvchold"))

    def test_start_loads_the_driver_the_keeper_and_the_watcher(self):
        self.run_sh(S60, "start")
        calls = self.calls()
        self.assertIn("modprobe uvcvideo", calls)
        self.assertIn("/usr/bin/uhusb", calls)
        self.assertLess(calls.index("/usr/bin/uhuvchold"), calls.index("/usr/bin/uhusb"))

    # --- on the bus and deaf (bench 2.1.49: «Failed to set UVC probe control : -71», the device still listed) ---------
    def deaf(self):
        self.camera(True)
        (self.root / "uhpip.dead").write_text("id=32c9:2004\n")

    def test_a_deaf_camera_on_a_port_without_a_switch_gets_the_port_started_again(self):
        self.deaf()
        self.tick(5)
        self.assertEqual(self.calls(), "")  # 25 s: it may only be slow to start
        self.assertNotIn("state=stuck", self.state())
        self.tick(1)
        calls = self.calls()
        self.assertIn("uhuvchold power 1 1 1 3", calls)  # the hub is asked, never assumed
        self.assertIn("no power switch on its port: USB port started again after 3 s (1)", calls)
        self.assertTrue((self.driver / "unbind").exists())
        self.assertTrue(self.state().startswith("state=stuck"))
        self.assertIn("power=no", self.state())
        self.tick(11)
        self.assertEqual(self.calls().count("uhuvchold power"), 1)  # asked once
        self.assertEqual(self.resets(), 1)  # and not in a storm: the next one a minute later
        self.tick(2)
        self.assertEqual(self.resets(), 2)

    def test_a_deaf_camera_on_a_port_with_a_switch_gets_its_power_cut(self):
        self.deaf()
        (self.root / "switch").write_text("")
        self.tick(6)
        self.assertIn("its port's power was cut for 3 s (1)", self.calls())
        self.assertFalse((self.driver / "unbind").exists())  # the controller is left alone
        (self.root / "uhpip.dead").unlink()  # its picture came
        self.tick(1)
        self.assertIn("USB camera back after 1", self.calls())
        self.assertTrue(self.state().startswith("state=ok"))

    def test_a_power_cut_that_did_not_help_is_not_tried_again(self):
        self.deaf()
        (self.root / "switch").write_text("")
        self.tick(6 + 12)
        self.assertEqual(self.calls().count("uhuvchold power"), 1)
        self.assertEqual(self.calls().count("power was cut"), 1)
        self.assertEqual(self.resets(), 1)
        self.assertIn("power=no", self.state())

    def test_a_deaf_camera_is_never_touched_while_armed_or_not_known(self):
        self.deaf()
        for word in ("1", "u"):
            self.station(armed=word)
            self.tick(8)
            self.assertNotIn("uhuvchold", self.calls())
            self.assertFalse((self.driver / "unbind").exists())
            self.assertTrue(self.state().startswith("state=waiting"), self.state())
        (self.root / "uh_station").unlink()  # no station at all: not known either
        self.tick(3)
        self.assertNotIn("uhuvchold", self.calls())
        self.station(armed=0)
        self.tick(1)
        self.assertIn("uhuvchold power", self.calls())

    def test_a_camera_that_is_only_slow_is_left_alone(self):
        self.deaf()
        self.tick(4)
        (self.root / "uhpip.dead").unlink()
        self.tick(4)
        self.assertEqual(self.calls(), "")
        self.assertFalse((self.driver / "unbind").exists())


if __name__ == "__main__":
    unittest.main()
