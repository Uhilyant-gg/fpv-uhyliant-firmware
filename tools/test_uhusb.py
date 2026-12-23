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
            # a second passes: the processor's counters move on (load_ok reads them before and after)
            "uhu-sleep": 'echo "sleep $*" >>"$UHT/calls"\n[ "$1" = 1 ] && [ -f "$UHT/stat" ] && {\n'
            'read -r b i <"$UHT/stat.step"; read -r n u ni s id rest <"$UHT/stat"\n'
            'echo "cpu $((u + b)) 0 $s $((id + i)) 0 0 0 0" >"$UHT/stat"; }\nexit 0\n',
            "modprobe": 'echo "modprobe $*" >>"$UHT/calls"\n',
            "killall": 'echo "killall $*" >>"$UHT/calls"\n',
            "start-stop-daemon": 'echo "start $*" >>"$UHT/calls"\n',
            "dmesg": 'echo x >>"$UHT/dmesg.calls"\ncat "$UHT/dmesg"\n',
            # the port's power: «no switch» (3) unless the test's hub has one
            # and its reset: refused (2) unless the test's device takes it
            "uhuvchold": 'echo "uhuvchold $*" >>"$UHT/calls"\n'
            'case "$1" in reset) [ -e "$UHT/resets" ] || exit 2 ;; *) [ -e "$UHT/switch" ] || exit 3 ;; esac\n',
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
        self.load(busy=40, temp=70)

    def load(self, busy, temp):
        """The camera's processor over the next second, %, and its chip's heat."""
        (self.root / "stat").write_text("cpu  1000 0 1000 8000 0 0 0 0 0 0\n")
        (self.root / "stat.step").write_text(f"{busy} {100 - busy}\n")
        (self.root / "temp").write_text(f"Temperature {temp}\n")

    def sh_calls(self):
        """What was done, without the one-second looks at the load."""
        return "".join(line + "\n" for line in self.calls().splitlines() if line != "sleep 1")

    # Windows cannot name a folder with «:»; the script takes the controller's name from the environment there.
    def bound(self, yes):
        path = self.driver / DEV.replace(":", "_")
        path.mkdir(exist_ok=True) if yes else path.rmdir()

    def kernel(self, text):
        (self.root / "dmesg").write_text("usb usb1: New USB device found, idVendor=1d6b, idProduct=0002\n" + text, newline="\n")

    def station(self, armed, at=95, name="uh_station"):
        (self.root / name).write_text(f"at={at}\narmed={armed}\nstation=192.0.2.10\n", newline="\n")

    def adapter(self, port="1-2", ids=("0bda", "8179"), klass="ff"):
        """Another USB device beside the camera (a hub's second port): a network adapter."""
        path = self.devices / port
        path.mkdir()
        (path / "idVendor").write_text(ids[0] + "\n")
        (path / "idProduct").write_text(ids[1] + "\n")
        (path / "busnum").write_text("1\n")
        (path / "devnum").write_text("7\n")
        (path / "bmAttributes").write_text("80\n")
        (path / f"{port}:1.0").mkdir()
        (path / f"{port}:1.0/bInterfaceClass").write_text(klass + "\n")

    def camera(self, there, own_power=False, number=2):
        path = self.devices / "1-1"
        if there:
            path.mkdir(exist_ok=True)
            (path / "idVendor").write_text("32c9\n")
            (path / "idProduct").write_text("2004\n")
            (path / "bDeviceClass").write_text("ef\n")
            (path / "devnum").write_text(f"{number}\n")
            # its own word about its power: «c0» = it has its own, «80» = it lives on the plug's
            (path / "bmAttributes").write_text("c0\n" if own_power else "80\n")
            (path / "1-1:1.0").mkdir(exist_ok=True)
            (path / "1-1:1.0/bInterfaceClass").write_text("0e\n")  # a video device

            (path / "authorized").write_text("1\n")
            (path / "busnum").write_text("1\n")
            (self.devices / "usb1/devnum").write_text("1\n")
        else:
            shutil.rmtree(path)

    def run_sh(self, script, *args, **more):
        env = dict(
            os.environ,
            UHU_STAT=(self.root / "stat").as_posix(),
            UHU_TEMP=(self.root / "temp").as_posix(),
            UHT=self.root.as_posix(),
            PATH=f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}",
            UHU_SYS=(self.root / "sys").as_posix(),
            UHU_HCD=DEV.replace(":", "_"),
            UHU_NOTE=(self.root / "uh_station").as_posix(),
            UHU_UPTIME=(self.root / "uptime").as_posix(),
            UHU_STATE=(self.root / "uhusb").as_posix(),
            UHU_SLEEP="uhu-sleep",
            UHU_DEAD=(self.root / "uhpip.dead").as_posix(),
            UHU_COUNT=(self.root / "uhusb.n").as_posix(),
            UHU_QUIET=(self.root / "uhpip.quiet").as_posix(),
            UHU_GROUND=(self.root / "uhusb.ground").as_posix(),
            UH_LIB=(OVERLAY / "usr/share/uhyliant/uh.sh").as_posix(),
            **more,
        )
        done = subprocess.run(["sh", script.as_posix(), *args], env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(done.returncode, 0, done.stderr)

    def tick(self, times=1, **more):
        for _ in range(times):
            self.run_sh(UHUSB, "tick", **more)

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
        # the controller is kept off a second at a time (the arm state is looked at in between): the seconds of each
        pauses, off = [], 0
        for line in self.calls().splitlines():
            if line == "sleep 1":
                off += 1
            elif off:
                pauses.append(off)
                off = 0
        # bench 2.1.50, fault D: it went on every 2-4 minutes for ever. Four tries, then the word, once
        self.assertEqual(pauses, [3, 10, 30, 60])
        self.assertEqual(self.resets(), 4)
        self.assertIn("state=power", self.state())
        self.assertEqual(self.calls().count("only its own power, off and on, helps now"), 1)

    def gone_for_good(self):
        """A camera that left the bus, and every try for it was made."""
        for n in range(6, 14):
            self.kernel(FAILED.format(n=n))
            self.tick(5)
        self.assertIn("state=power", self.state())
        self.assertEqual(self.resets(), 4)

    def looked_at_the_kernel(self):
        path = self.root / "dmesg.calls"
        return len(path.read_text().split()) if path.exists() else 0

    def test_given_up_on_a_camera_off_the_bus_nothing_more_is_done_or_said_or_read(self):
        self.gone_for_good()
        calls, state, looks = self.calls(), self.state(), self.looked_at_the_kernel()
        for n in range(14, 50):  # 15 minutes more, the kernel's log moving on
            self.kernel(FAILED.format(n=n))
            self.tick(5)
        self.assertEqual(self.calls(), calls, "something was done or logged after the word")
        self.assertEqual(self.state(), state)
        self.assertEqual(self.looked_at_the_kernel(), looks, "the kernel's log was read for a given-up camera")

    def test_deaf_on_the_bus_then_off_it_the_tries_are_counted_together_and_end(self):
        """The bench's own case: the deaf thermal camera fell off the bus after the first tries for it."""
        self.camera(True)
        (self.root / "uhpip.dead").write_text("id=32c9:2004\n")
        self.tick(14)  # two tries for a deaf device on the bus
        self.assertIn("tries=2", self.state())
        self.camera(False)
        (self.root / "uhpip.dead").unlink()
        for n in range(6, 40):
            self.kernel(FAILED.format(n=n))
            self.tick(5)
        self.assertIn("state=power", self.state())
        self.assertLessEqual(self.calls().count("USB port started again"), 4)
        self.assertEqual(self.calls().count("only its own power, off and on, helps now"), 1)

    def test_silent_after_our_own_restart_of_the_port_is_not_unplugged_the_word_still_comes(self):
        """The end of the bench: after a restart the kernel says only that its own hub went with the controller."""
        own = "usb usb1-port1: unable to enumerate USB device\nSstar-ehci-1 soc:Sstar-ehci-1: remove, state 1\nusb usb1: USB disconnect, device number 1\n"
        self.tick(2)
        self.assertEqual(self.resets(), 1)
        self.kernel(FAILED.format(n=5) + own)
        self.tick(60)
        self.assertEqual(self.resets(), 4)
        self.assertIn("state=power", self.state())
        self.assertEqual(self.calls().count("only its own power, off and on, helps now"), 1)

    def test_a_camera_really_unplugged_is_still_forgotten(self):
        self.tick(2)
        self.kernel(FAILED.format(n=5) + "usb 1-1: New USB device found, idVendor=32c9\nusb 1-1: USB disconnect, device number 6\n")
        self.tick(30)
        self.assertEqual(self.resets(), 1)
        self.assertEqual(self.state(), "")

    def test_given_up_off_the_bus_and_powered_anew_it_is_back_by_itself_with_no_restart(self):
        self.gone_for_good()
        self.camera(True)
        self.tick()
        self.assertIn("state=ok", self.state())
        self.assertIn("back after 4", self.calls())
        self.tick(5)
        self.assertEqual(self.resets(), 4)

    def test_given_up_off_the_bus_then_armed_the_calm_word_and_still_nothing_done(self):
        self.gone_for_good()
        calls = self.calls()
        for armed in (1, "u"):
            self.station(armed)
            self.tick(3)
            self.assertIn("state=later", self.state(), armed)
            self.assertNotIn("state=power", self.state(), armed)
        (self.root / "uh_station").unlink()
        self.tick(3)
        self.assertIn("state=later", self.state(), "no station at all is flight too")
        self.station(armed=0)
        self.tick()
        self.assertIn("state=power", self.state())
        self.assertEqual(self.calls(), calls, "something was done or logged")

    def test_it_came_back_and_left_again_at_once_no_new_tries_and_the_word_is_not_said_twice(self):
        self.gone_for_good()
        self.camera(True)
        self.tick(3)
        self.camera(False)
        for n in range(20, 24):
            self.kernel(FAILED.format(n=n))
            self.tick(5)
        self.assertEqual(self.resets(), 4)
        self.assertIn("state=power", self.state())
        self.assertEqual(self.calls().count("only its own power, off and on, helps now"), 1)

    def test_two_good_minutes_after_it_came_back_and_a_new_trouble_gets_its_own_tries(self):
        self.gone_for_good()
        self.camera(True)
        self.tick(30)
        self.camera(False)
        for n in range(20, 23):
            self.kernel(FAILED.format(n=n))
            self.tick(5)
        self.assertGreater(self.resets(), 4)

    def test_armed_before_the_tries_are_done_it_waits_and_the_word_comes_after_the_landing(self):
        self.tick(2)
        self.assertEqual(self.resets(), 1)
        self.station(armed=1)
        for n in range(6, 20):
            self.kernel(FAILED.format(n=n))
            self.tick(5)
        self.assertEqual(self.resets(), 1, "the controller was started again while armed")
        self.assertIn("state=waiting", self.state())
        self.station(armed=0)
        for n in range(20, 30):
            self.kernel(FAILED.format(n=n))
            self.tick(5)
        self.assertEqual(self.resets(), 4)
        self.assertIn("state=power", self.state())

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
        # the keeper of the stream is not stopped: with the bus still alive that would be a «stop» to the device
        self.assertNotIn("uhuvchold", calls)

    def test_start_loads_the_driver_the_keeper_and_the_watcher(self):
        self.run_sh(S60, "start")
        calls = self.calls()
        self.assertIn("modprobe uvcvideo", calls)
        self.assertIn("/usr/bin/uhusb", calls)
        self.assertLess(calls.index("/usr/bin/uhuvchold"), calls.index("/usr/bin/uhusb"))

    # --- on the bus and deaf (bench 2.1.49: «Failed to set UVC probe control : -71», the device still listed) ---------
    def deaf(self, **how):
        self.camera(True, **how)
        (self.root / "uhpip.dead").write_text("id=32c9:2004\n")

    def power_cuts(self):
        return self.calls().count("uhuvchold power")

    def test_a_deaf_camera_gets_its_own_port_reset_first(self):
        self.deaf()
        (self.root / "resets").write_text("")
        self.tick(5)
        self.assertEqual(self.calls(), "")  # 25 s: it may only be slow to start
        self.assertNotIn("state=stuck", self.state())
        self.tick(1)
        calls = self.calls()
        self.assertIn("uhuvchold reset 1 2", calls)  # this device only
        self.assertIn("its port was reset (1)", calls)
        self.assertEqual(self.power_cuts(), 0)
        self.assertFalse((self.driver / "unbind").exists())  # the controller is left alone
        self.assertTrue(self.state().startswith("state=stuck"))
        (self.root / "uhpip.dead").unlink()  # its picture came
        self.tick(1)
        self.assertIn("USB camera back after 1", self.calls())
        self.assertTrue(self.state().startswith("state=ok"))

    def test_a_deaf_camera_with_its_own_power_never_gets_the_ports_power_cut(self):
        # the owner's thermal camera is fed by its own BEC (2026-12-23): the plug's power is not what keeps it alive
        self.deaf(own_power=True)
        (self.root / "switch").write_text("")  # even where the hub could
        (self.root / "resets").write_text("")
        self.tick(6 + 6 + 6)
        calls = self.calls()
        self.assertEqual(self.power_cuts(), 0)
        self.assertIn("its port was reset (1)", calls)
        self.assertIn("it has its own power: USB port started again after 3 s (2)", calls)
        self.assertIn("it has its own power: USB port started again after 10 s (3)", calls)

    def test_a_deaf_camera_on_the_plugs_power_gets_it_cut_where_the_hub_can(self):
        self.deaf()
        (self.root / "switch").write_text("")
        self.tick(6)
        calls = self.calls()
        self.assertIn("uhuvchold reset 1 2", calls)  # asked first, refused by this device
        self.assertIn("uhuvchold power 1 1 1 3", calls)  # the hub is asked, never assumed
        self.assertIn("its port's power was cut for 3 s (1)", calls)
        self.assertFalse((self.driver / "unbind").exists())

    def test_a_power_cut_that_did_not_help_means_the_power_is_not_ours(self):
        # a device may say «I live on the plug» and have its own supply all the same
        self.deaf()
        (self.root / "switch").write_text("")
        self.tick(6 + 6)
        self.assertEqual(self.power_cuts(), 1)
        self.assertEqual(self.resets(), 1)  # the next try is the controller
        self.assertIn("power=no", self.state())
        self.tick(6)
        self.assertEqual(self.power_cuts(), 1)

    def test_no_switch_on_the_port_the_controller_is_started_again(self):
        self.deaf()
        self.tick(6)
        calls = self.calls()
        self.assertIn("uhuvchold power 1 1 1 3", calls)
        self.assertIn("no power switch on its port: USB port started again after 3 s (1)", calls)
        self.assertTrue((self.driver / "unbind").exists())

    def test_after_three_tries_it_gives_up_says_so_once_and_does_nothing_more(self):
        self.deaf(own_power=True)
        self.tick(6 + 6 + 6)
        self.assertEqual(self.resets(), 3)
        self.assertTrue(self.state().startswith("state=stuck"))
        self.tick(6)
        self.assertTrue(self.state().startswith("state=power"), self.state())  # Waybeam: «usb-power» to the station
        said = self.calls()
        self.assertEqual(said.count("only its own power, off and on, helps now"), 1)
        self.tick(200)  # a quarter of an hour
        self.assertEqual(self.calls(), said)  # nothing tried, nothing said again
        self.assertTrue(self.state().startswith("state=power"))

    def test_a_given_up_camera_that_was_powered_anew_is_asked_again(self):
        self.deaf(own_power=True)
        self.tick(6 * 4)
        self.assertTrue(self.state().startswith("state=power"))
        self.camera(True, own_power=True, number=5)  # off and on: a new device on the bus
        self.tick(1)
        self.assertFalse((self.root / "uhpip.dead").exists())  # Waybeam's word is taken back: it asks at once
        self.assertEqual(self.state(), "state=ok\ntries=0\n")
        self.assertIn("on the bus anew", self.calls())

    def test_the_tries_of_one_trouble_are_kept_while_the_camera_comes_and_goes(self):
        # the controller's restart makes it a new device: Waybeam takes its note back and writes it again when the
        # device is as deaf as before. That is the same trouble, not a new one with three more tries
        self.deaf(own_power=True)
        for _ in range(3):
            self.tick(6)
            (self.root / "uhpip.dead").unlink()
            self.tick(2)
            (self.root / "uhpip.dead").write_text("id=32c9:2004\n")
        self.assertEqual(self.resets(), 3)
        self.tick(6)
        self.assertTrue(self.state().startswith("state=power"), self.state())
        self.assertEqual(self.resets(), 3)

    def test_two_good_minutes_and_the_old_trouble_is_forgotten(self):
        self.deaf(own_power=True)
        self.tick(6)
        (self.root / "uhpip.dead").unlink()
        self.tick(30)
        self.assertIn("tries=0", self.state())

    # --- deaf in flight (owner 2026-12-23: «якщо пропаде в польоті, то потрібно відновлювати теж») --------------------
    def air_resets(self):
        return self.calls().count("uhuvchold reset")

    def test_armed_only_the_devices_own_port_is_reset_with_growing_pauses(self):
        self.deaf()
        (self.root / "switch").write_text("")  # even where the hub could cut the power
        self.station(armed=1)
        self.tick(1)
        self.assertEqual(self.air_resets(), 1)  # at once: Waybeam asked it three times already
        self.assertTrue(self.state().startswith("state=air"))
        self.tick(1)
        self.assertEqual(self.air_resets(), 1)
        self.tick(1)
        self.assertEqual(self.air_resets(), 2)  # 10 s later
        self.tick(5)
        self.assertEqual(self.air_resets(), 2)
        self.tick(1)
        self.assertEqual(self.air_resets(), 3)  # 30 s later
        self.assertTrue(self.state().startswith("state=later"), self.state())  # the station: «після посадки»
        self.tick(11)
        self.assertEqual(self.air_resets(), 3)
        self.tick(1)
        self.assertEqual(self.air_resets(), 4)  # then once a minute
        self.tick(60)
        self.assertEqual(self.air_resets(), 9)
        calls = self.calls()
        self.assertNotIn("uhuvchold power", calls)  # never the power
        self.assertFalse((self.driver / "unbind").exists())  # never the controller: the switch is off
        self.assertEqual(calls.count("logger"), 3)  # the log is not filled for an hour of flight

    def test_the_arm_state_not_known_is_flight_too(self):
        self.deaf()
        (self.root / "switch").write_text("")
        self.station(armed="u")
        self.tick(10)
        self.assertGreaterEqual(self.air_resets(), 3)
        self.assertNotIn("uhuvchold power", self.calls())
        self.assertFalse((self.driver / "unbind").exists())
        self.assertTrue(self.state().startswith("state=later"))

    # --- review of 2026-12-23 -----------------------------------------------------------------------------------
    def test_another_device_on_the_bus_is_never_touched_for_the_camera(self):
        """S1: the deaf camera left the bus (a hub, a network adapter beside it), Waybeam's note is still there: no
        reset, no power cut, no controller restart for «the first device that is no hub»."""
        self.deaf()
        self.adapter()
        self.camera(False)
        for armed in (1, 0):
            self.station(armed=armed)
            self.tick(30)
            self.assertEqual(self.sh_calls(), "", f"armed={armed}")
            self.assertFalse((self.driver / "unbind").exists())

    def test_with_another_device_beside_it_only_the_camera_is_reset(self):
        self.adapter(port="1-0")  # found first
        self.deaf()
        self.station(armed=1)
        self.tick(3)
        self.assertIn("uhuvchold reset 1 2", self.calls())
        self.assertNotIn("uhuvchold reset 1 7", self.calls())

    def test_a_named_device_without_a_video_interface_is_left_alone(self):
        self.adapter(ids=("32c9", "2004"))  # the id Waybeam named, and nothing of a camera in it
        (self.root / "uhpip.dead").write_text("id=32c9:2004\n")
        self.station(armed=1)
        self.tick(10)
        self.assertEqual(self.sh_calls(), "")
        (self.root / "uhpip.dead").write_text("\n")  # a note that names nothing
        self.camera(True)
        self.tick(10)
        self.assertEqual(self.sh_calls(), "")

    def test_given_up_on_the_ground_then_armed_the_calm_word_and_a_try_a_minute(self):
        """S2: «вимкніть і ввімкніть її живлення» is not said in flight."""
        self.deaf(own_power=True)
        self.tick(6 * 4)
        self.assertTrue(self.state().startswith("state=power"))
        said = self.calls().count("logger")
        self.station(armed=1)
        self.tick(1)
        self.assertTrue(self.state().startswith("state=later"), self.state())  # Waybeam: «usb-later»
        self.assertEqual(self.air_resets(), 2)  # the ground's one, and one now
        self.tick(12)
        self.assertEqual(self.air_resets(), 3)  # once a minute
        self.assertEqual(self.resets(), 3)  # the controller: not once more
        self.station(armed=0)
        self.tick(1)
        self.assertTrue(self.state().startswith("state=power"), self.state())  # landed: given up, as it was
        self.tick(30)
        self.assertEqual(self.resets(), 3)  # the ground's three tries are not made again
        self.assertEqual(self.calls().count("logger"), said)  # and nothing is said twice

    def test_a_station_whose_word_goes_to_and_fro_does_not_get_new_ground_tries_each_time(self):
        self.deaf(own_power=True)
        for _ in range(12):
            self.station(armed=1)
            self.tick(2)
            self.station(armed=0)
            self.tick(8)
        self.assertEqual(self.resets(), 3)
        self.assertTrue(self.state().startswith("state=power"), self.state())

    def test_armed_in_the_middle_of_a_ground_try_the_controller_is_back_at_once(self):
        self.deaf(own_power=True)
        self.tick(6 + 6)  # the reset (refused: the controller for 3 s), then the controller for 3 s
        # the third try keeps it off for 10 s; the station says «armed» after the second of them
        sleep = self.root / "bin/uhu-sleep"
        armed = '[ "$(grep -c "^sleep 1$" "$UHT/calls")" -ge $((N + 2)) ] && printf "at=95\\narmed=1\\nstation=192.0.2.10\\n" >"$UHT/uh_station"\n'
        n = self.calls().count("sleep 1")
        sleep.write_text(sleep.read_text().replace("exit 0\n", f"N={n}\n{armed}exit 0\n"), newline="\n")
        before = self.calls().count("sleep 1")
        self.tick(6)
        self.assertEqual(self.resets(), 3)
        self.assertLessEqual(self.calls().count("sleep 1") - before, 3, "kept off for the whole 10 s though armed")
        self.assertFalse((self.driver / "unbind").exists() and not (self.driver / "bind").exists())
        self.assertEqual((self.driver / "bind").read_text().strip(), DEV.replace(":", "_"))  # brought back

    def test_a_heat_that_cannot_be_read_is_no_room_for_a_try(self):
        self.deaf()
        self.station(armed=1)
        (self.root / "temp").unlink()
        self.tick(5)
        self.assertEqual(self.air_resets(), 0)

    def test_no_station_at_all_is_flight_too(self):
        self.deaf()
        (self.root / "uh_station").unlink()
        self.tick(10)
        self.assertGreaterEqual(self.air_resets(), 3)
        self.assertNotIn("uhuvchold power", self.calls())
        self.assertFalse((self.driver / "unbind").exists())

    def test_armed_a_try_waits_while_the_processor_or_the_chip_is_over_the_load_guards_limits(self):
        self.deaf()
        self.station(armed=1)
        self.load(busy=95, temp=70)
        self.tick(4)
        self.assertEqual(self.air_resets(), 0)
        self.assertEqual(self.sh_calls(), "")
        self.load(busy=40, temp=90)
        self.tick(4)
        self.assertEqual(self.air_resets(), 0)
        (self.root / "stat").unlink()  # cannot be read: that is not «room»
        self.tick(2)
        self.assertEqual(self.air_resets(), 0)
        self.load(busy=84, temp=85)
        self.tick(1)
        self.assertEqual(self.air_resets(), 1)  # the first look with room

    def test_the_switch_on_lets_the_controller_be_started_again_armed_once(self):
        self.deaf()
        (self.root / "switch").write_text("")
        self.station(armed=1)
        self.tick(9, UHU_ARMED_CONTROLLER="1")
        self.assertEqual(self.air_resets(), 2)
        self.assertEqual(self.resets(), 1)  # the third try
        self.assertTrue((self.driver / "unbind").exists())
        self.tick(30, UHU_ARMED_CONTROLLER="1")
        self.assertEqual(self.resets(), 1)  # once
        self.assertNotIn("uhuvchold power", self.calls())  # the power: never armed, whatever the switch

    def test_a_camera_the_kernel_cannot_reach_is_left_alone_armed_unless_the_switch_is_on(self):
        self.station(armed=1)
        self.tick(6)
        self.assertEqual(self.resets(), 0)
        self.assertTrue(self.state().startswith("state=waiting"))
        self.tick(3, UHU_ARMED_CONTROLLER="1")
        self.assertGreaterEqual(self.resets(), 1)

    def test_after_the_landing_the_grounds_tries_begin_at_once(self):
        self.deaf(own_power=True)
        self.station(armed=1)
        self.tick(12)
        self.assertTrue(self.state().startswith("state=later"))
        self.assertFalse((self.driver / "unbind").exists())
        air = self.air_resets()
        self.station(armed=0)
        self.tick(1)  # the first look on the ground
        calls = self.calls()
        self.assertIn("after the landing", calls)
        self.assertEqual(self.air_resets(), air + 1)  # the ground's first try: the reset (refused by this device)…
        self.assertEqual(self.resets(), 1)  # …so the controller, which the air never touched
        self.tick(6 * 3)
        self.assertTrue(self.state().startswith("state=power"), self.state())  # and the ground's end

    def test_a_reset_that_woke_it_in_flight_ends_the_trouble(self):
        self.deaf()
        (self.root / "resets").write_text("")
        self.station(armed=1)
        self.tick(1)
        self.assertIn("in flight: its port was reset (1)", self.calls())
        (self.root / "uhpip.dead").unlink()  # its picture came
        self.tick(1)
        self.assertTrue(self.state().startswith("state=ok"))

    def test_a_camera_that_is_only_slow_is_left_alone(self):
        self.deaf()
        self.tick(4)
        (self.root / "uhpip.dead").unlink()
        self.tick(4)
        self.assertEqual(self.calls(), "")
        self.assertFalse((self.driver / "unbind").exists())

    # --- review of #89 ------------------------------------------------------------------------------------------
    def test_on_the_ground_too_the_controller_is_never_started_again_beside_another_device(self):
        """A network adapter on the same hub would go with the bus: only the camera's own port is reset."""
        self.adapter(port="1-0")
        self.deaf()
        self.tick(60)
        calls = self.calls()
        self.assertFalse((self.driver / "unbind").exists(), calls)
        self.assertNotIn("USB port started again", calls)
        self.assertIn("another device is on the bus: only its own port was reset", calls)
        self.assertIn("uhuvchold reset 1 2", calls)
        self.assertNotIn("uhuvchold reset 1 7", calls)
        self.assertNotIn("uhuvchold power 1 1 2", calls)
        self.assertTrue(self.state().startswith("state=power"), self.state())

    def test_a_hub_beside_it_is_nobody_the_controller_is_started_again_as_before(self):
        self.adapter(port="1-0", ids=("05e3", "0608"), klass="09")
        (self.devices / "1-0/bDeviceClass").write_text("09\n")
        self.deaf()
        self.tick(6)
        self.assertIn("USB port started again after 3 s (1)", self.calls())
        self.assertTrue((self.driver / "unbind").exists())

    def test_it_comes_back_and_is_truly_disconnected_over_and_over_the_restarts_end_for_this_power_on(self):
        """Each true «USB disconnect» forgets the state (an unplugged camera's must be forgotten), so each round got
        its own tries: bounded by the count since the power-on, then the word, once."""
        n = 5
        for _ in range(12):
            n += 1
            self.kernel(FAILED.format(n=n))
            self.tick(2)  # the kernel gave up: one start of the port
            self.camera(True)
            self.kernel("usb 1-1: New USB device found, idVendor=32c9, idProduct=2004\n")
            self.tick(2)
            self.camera(False)
            self.kernel("usb 1-1: New USB device found, idVendor=32c9\nusb 1-1: USB disconnect, device number 6\n")
            self.tick(2)
            self.assertEqual(self.state(), "")
        self.assertEqual(self.resets(), 12)
        for _ in range(10):
            n += 1
            self.kernel(FAILED.format(n=n))
            self.tick(5)
            self.camera(True)
            self.tick(2)
            self.camera(False)
            self.kernel("usb 1-1: New USB device found, idVendor=32c9\nusb 1-1: USB disconnect, device number 6\n")
            self.tick(2)
        self.assertEqual(self.resets(), 12, "more starts of the port than the bound for one power-on")
        n += 1
        self.kernel(FAILED.format(n=n))
        self.tick(5)
        self.assertIn("state=power", self.state())

    def test_waybeam_asks_whether_it_is_on_the_ground_and_only_a_known_not_armed_says_yes(self):
        ground = self.root / "uhusb.ground"
        self.camera(True)
        self.tick(3)
        self.assertFalse(ground.exists(), "said without being asked")
        (self.root / "uhpip.quiet").write_text("id=046d:0825\n")
        self.tick()
        self.assertEqual(ground.read_text(), "at=100\n")
        for armed in (1, "u"):
            self.station(armed)
            self.tick()
            self.assertFalse(ground.exists(), f"armed={armed}: «on the ground» was said")
        self.station(armed=0)
        self.tick()
        self.assertTrue(ground.exists())
        self.station(armed=0, at=30)  # an old word is no word
        self.tick()
        self.assertFalse(ground.exists(), "a stale «not armed» was taken")
        (self.root / "uh_station").unlink()
        self.tick()
        self.assertFalse(ground.exists(), "no station at all: «on the ground» was said")
        self.station(armed=0)
        self.station(armed=1, name="uh_station.a1b2c3")  # another station says «armed»
        self.tick()
        self.assertFalse(ground.exists(), "one station says «armed»")
        (self.root / "uh_station.a1b2c3").unlink()
        self.tick()
        self.assertTrue(ground.exists())
        (self.root / "uhpip.quiet").unlink()  # the question is withdrawn: so is the answer
        self.tick()
        self.assertFalse(ground.exists())
        self.assertEqual(self.sh_calls(), "", "something was done to a working camera")


if __name__ == "__main__":
    unittest.main()
