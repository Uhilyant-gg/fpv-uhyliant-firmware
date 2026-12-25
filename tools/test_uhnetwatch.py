"""uhmac (one MAC for life) and uhnetwatch (a dead network restarts the camera) with stand-in camera commands."""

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
    "fw_printenv": '[ "$1" = -n ] && shift\nf="$UHT/env/$1"\n[ -f "$f" ] || exit 1\ncat "$f"\n',
    "fw_setenv": 'echo "fw_setenv $*" >>"$UHT/calls"\n'
    'if [ -n "$2" ]; then echo "$2" >"$UHT/env/$1"; else rm -f "$UHT/env/$1"; fi\n',
    "ipcinfo": '[ "$1" = -i ] && [ -f "$UHT/serial" ] && cat "$UHT/serial"\n',
    "logger": 'echo "logger $*" >>"$UHT/calls"\n',
    "ip": 'echo "ip $*" >>"$UHT/calls"\ncase "$*" in *route*) [ -f "$UHT/gw" ] && echo "default via $(cat "$UHT/gw") dev eth0" ;; esac\nexit 0\n',
    "arping": 'echo "arping $*" >>"$UHT/calls"\n[ -f "$UHT/gw_answers" ]\n',
    "pidof": '[ "$1" = watchdog ] && [ -f "$UHT/watchdog_pid" ] && cat "$UHT/watchdog_pid" && exit 0\n'
    '[ "$1" = sysupgrade ] && [ -f "$UHT/updating" ] && echo 99 && exit 0\nexit 1\n',
    "kill": 'echo "kill $*" >>"$UHT/calls"\n',
    "reboot": 'echo "reboot $*" >>"$UHT/calls"\n',
    "sleep": "exit 0\n",
    "sync": "exit 0\n",
    "logread": 'echo "the last log line from 203.0.113.77"\n',
}


@unittest.skipUnless(shutil.which("sh"), "needs sh")
class Base(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhnet-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        for sub in ("env", "bin", "run", "pids", "etc", "sys/eth0/statistics"):
            (self.root / sub).mkdir(parents=True)
        for name, text in STANDINS.items():
            path = self.root / "bin" / name
            path.write_text("#!/bin/sh\n" + text, newline="\n")
            path.chmod(0o755)
        (self.root / "uptime").write_text("1000.00 900.00\n")
        self.set_link(carrier=1, rx=100)

    def set_link(self, carrier=1, rx=100):
        (self.root / "sys/eth0/carrier").write_text(f"{carrier}\n")
        (self.root / "sys/eth0/statistics/rx_packets").write_text(f"{rx}\n")

    def calls(self):
        path = self.root / "calls"
        return path.read_text().splitlines() if path.exists() else []

    def run_it(self, script, *args):
        env = dict(
            os.environ,
            UHT=str(self.root),
            PATH=f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}",
            DEV=str(self.root / "dev"),
            UHNW_SYS=str(self.root / "sys"),
            UHNW_RUN=str(self.root / "run"),
            UHNW_PIDS=str(self.root / "pids"),
            UHNW_DIR=str(self.root / "etc"),
            UHNW_UPTIME=str(self.root / "uptime"),
            UHNW_KILL=str(self.root / "bin" / "kill"),
        )
        shell = os.environ.get("UHWG_SH", "sh").split()
        done = subprocess.run([*shell, str(BIN / script), *args], capture_output=True, text=True, env=env, timeout=30)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done


class UhmacTest(Base):
    def test_a_camera_with_its_own_mac_is_never_touched(self):
        (self.root / "env/ethaddr").write_text("02:37:f2:b2:ee:0d\n")
        (self.root / "serial").write_text("0123456789ab\n")
        self.run_it("uhmac", "start")
        self.assertEqual((self.root / "env/ethaddr").read_text().strip(), "02:37:f2:b2:ee:0d")
        self.assertFalse([c for c in self.calls() if c.startswith("fw_setenv")])

    def test_no_mac_gets_the_same_one_from_the_chip_every_time(self):
        (self.root / "serial").write_text("0123456789AB\n")
        self.run_it("uhmac", "start")
        first = (self.root / "env/ethaddr").read_text().strip()
        self.assertRegex(first, r"^02(:[0-9a-f]{2}){5}$")
        (self.root / "env/ethaddr").unlink()  # the chip erased whole again
        self.run_it("uhmac", "start")
        self.assertEqual((self.root / "env/ethaddr").read_text().strip(), first)
        self.assertEqual(self.run_it("uhmac", "derive").stdout.strip(), first)

    def test_two_chips_get_two_macs(self):
        (self.root / "serial").write_text("0123456789ab\n")
        one = self.run_it("uhmac", "derive").stdout.strip()
        (self.root / "serial").write_text("0123456789ac\n")
        self.assertNotEqual(self.run_it("uhmac", "derive").stdout.strip(), one)

    def test_placeholders_are_replaced(self):
        (self.root / "serial").write_text("0123456789ab\n")
        for bad in ("00:00:23:34:45:66", "10:20:30:40:50:60", "01:00:5e:00:00:01", "junk"):
            (self.root / "env/ethaddr").write_text(bad + "\n")
            self.run_it("uhmac", "start")
            self.assertRegex((self.root / "env/ethaddr").read_text().strip(), r"^02(:[0-9a-f]{2}){5}$", bad)

    def test_no_serial_leaves_it_to_openipc(self):
        for serial in (None, "000000000000", "ffffffffffff", "$(reboot)"):
            if serial is None:
                (self.root / "serial").unlink(missing_ok=True)
            else:
                (self.root / "serial").write_text(serial + "\n")
            self.run_it("uhmac", "start")
            self.assertFalse((self.root / "env/ethaddr").exists(), serial)
        self.assertFalse([c for c in self.calls() if c.startswith(("fw_setenv", "reboot"))])


class UhnetwatchTest(Base):
    def setUp(self):
        super().setUp()
        (self.root / "gw").write_text("192.0.2.1\n")
        (self.root / "watchdog_pid").write_text("760\n")
        (self.root / "pids/udhcpc.eth0.pid").write_text("850\n")

    def ticks(self, n):
        for _ in range(n):
            self.run_it("uhnetwatch", "tick")

    def restarted(self):
        return "kill -STOP 760" in self.calls()

    def test_a_live_network_does_nothing(self):
        (self.root / "gw_answers").write_text("")
        self.ticks(60)
        self.assertFalse([c for c in self.calls() if c.startswith(("kill", "reboot", "ip link"))])

    def test_dead_network_bounces_the_link_then_restarts_the_camera(self):
        self.ticks(11)  # 55 s
        self.assertNotIn("ip link set eth0 down", self.calls())
        self.ticks(1)  # 60 s: the link bounced once, DHCP asked again
        self.assertIn("ip link set eth0 down", self.calls())
        self.assertIn("ip link set eth0 up", self.calls())
        self.assertIn("kill -USR1 850", self.calls())
        self.ticks(11)  # 115 s
        self.assertFalse(self.restarted())
        self.assertEqual(self.calls().count("ip link set eth0 down"), 1, "bounced once only")
        self.ticks(1)  # 120 s: the watchdog's petter stopped, then a plain reboot if still alive
        self.assertTrue(self.restarted())
        self.assertEqual(self.calls()[-1], "reboot -f")
        last = (self.root / "etc/netwatch.last").read_text()
        self.assertIn("dead=120", last)
        self.assertIn("restarts=1", last)
        self.assertEqual((self.root / "etc/netwatch.count").read_text().strip(), "1")
        log = (self.root / "etc/lastlog.txt").read_text()
        self.assertIn("the last log line", log)
        self.assertNotIn("203.0.113", log, "no address on the flash")

    def test_the_agents_numbers_are_kept_beside_the_log(self):
        (self.root / "run/uhtape").write_text("up=900 temp=612\n")
        self.ticks(24)
        self.assertIn("# tape\nup=900 temp=612", (self.root / "etc/lastlog.txt").read_text())

    def test_a_silent_router_with_frames_arriving_is_a_live_network(self):
        """Audit 2.1.48 W3: PC and camera on one switch, the router off: the video worked and the camera restarted."""
        for i in range(60):
            self.set_link(rx=100 + i)
            self.ticks(1)
        self.assertFalse(self.restarted())
        self.assertNotIn("ip link set eth0 down", self.calls())

    def fresh(self, name, armed):
        (self.root / "run" / name).write_text(f"at=990\narmed={armed}\nstation=x\n")

    def test_no_bounce_and_no_restart_on_any_fresh_note_armed_or_unknown(self):
        for name in ("uh_station", "uh_station.0a1b2c3d"):
            for armed in ("1", "u"):
                self.fresh("uh_station.ffff0000", 0)
                self.fresh(name, armed)
                self.ticks(26)
                self.assertFalse(self.restarted(), (name, armed))
                self.assertNotIn("ip link set eth0 down", self.calls(), (name, armed))
                for old in (self.root / "run").iterdir():
                    old.unlink()

    def test_unknown_waits_15_min_after_the_last_word(self):
        """The network dead, the last word «unknown» long ago: maybe in the air, so not in 2 min; but a camera that
        nobody reads the arm state of must come back some day."""
        (self.root / "run/uh_station").write_text("at=800\narmed=u\nstation=x\n")
        self.ticks(120)  # 10 min
        self.assertFalse(self.restarted())
        self.ticks(61)
        self.assertTrue(self.restarted())

    def test_restarts_in_a_row_wait_longer(self):
        (self.root / "etc/netwatch.count").write_text("1\n")
        self.ticks(47)  # 235 s
        self.assertFalse(self.restarted())
        self.ticks(1)  # 240 s
        self.assertTrue(self.restarted())

    def test_a_quiet_ten_minutes_forgets_the_restarts(self):
        (self.root / "etc/netwatch.count").write_text("2\n")
        (self.root / "gw_answers").write_text("")
        self.ticks(120)
        self.assertFalse((self.root / "etc/netwatch.count").exists())

    def test_the_link_down_after_our_own_bounce_still_counts_as_dead(self):
        self.ticks(12)  # 60 s: bounced
        self.set_link(carrier=0)
        self.ticks(3)  # autonegotiation: 15 s without carrier
        self.set_link(carrier=1)
        self.ticks(9)  # 120 s since the network died
        self.assertTrue(self.restarted())
        self.assertEqual(self.calls().count("ip link set eth0 down"), 1)

    def test_cable_out_long_after_the_bounce_is_not_dead(self):
        self.ticks(12)
        self.set_link(carrier=0)
        self.ticks(60)
        self.set_link(carrier=1)
        self.ticks(23)  # 115 s dead again since the cable came back
        self.assertFalse(self.restarted())

    def test_no_cable_is_not_the_cameras_fault(self):
        self.set_link(carrier=0)
        self.ticks(60)
        self.assertFalse(self.restarted())
        self.assertNotIn("ip link set eth0 down", self.calls())

    def test_network_back_starts_over(self):
        self.ticks(20)
        (self.root / "gw_answers").write_text("")
        self.ticks(1)
        (self.root / "gw_answers").unlink()
        self.ticks(20)  # 100 s dead since it came back
        self.assertFalse(self.restarted())

    def test_without_gateway_incoming_frames_mean_alive(self):
        (self.root / "gw").unlink()
        for i in range(40):
            self.set_link(rx=100 + i)
            self.ticks(1)
        self.assertFalse(self.restarted())
        self.ticks(24)  # nothing came in for 120 s
        self.assertTrue(self.restarted())

    def test_never_while_updating_starting_or_armed(self):
        (self.root / "updating").write_text("")
        self.ticks(60)
        self.assertFalse(self.restarted())
        (self.root / "updating").unlink()
        (self.root / "uptime").write_text("30.00 20.00\n")
        self.ticks(60)
        self.assertFalse(self.restarted())
        (self.root / "uptime").write_text("1000.00 900.00\n")
        (self.root / "run/uh_station").write_text("at=900\narmed=1\nstation=x\n")
        self.ticks(60)
        self.assertFalse(self.restarted())
        self.assertIn("ip link set eth0 down", self.calls(), "the link is still bounced")
        (self.root / "run/uh_station").write_text("at=900\narmed=0\nstation=x\n")
        self.ticks(1)
        self.assertTrue(self.restarted())

    def controller(self, armed, at=999, fly=0):
        (self.root / "run/uhagent.armed").write_text(f"armed={armed}\nat={at}\nfly={fly}\n")

    def port(self, protocol, wire=b""):
        """The controller this start found and what its port holds: a file, so the answer is there at every look."""
        (self.root / "dev").mkdir(exist_ok=True)
        (self.root / "dev/ttyS3").write_bytes(wire)
        found = f"status=found\nport=/dev/ttyS3\nbaud=115200\nprotocol={protocol}\n"
        (self.root / "run/uhfc.state").write_text(found if protocol else "status=none\n")

    def asked(self):
        return (self.root / "dev/ttyS3").read_bytes().count(b"$M<\x00ee")

    def test_the_controller_is_asked_before_the_restart(self):
        """Armed by its own radio after everybody's «not armed»; then the network died."""
        (self.root / "run/uh_station").write_text("at=900\narmed=0\nstation=x\n")
        for ticks, wire in ((26, msp_status(True)), (1, b"")):
            (self.root / "run/uh.armed").unlink(missing_ok=True)
            self.port("MSP", wire)
            self.ticks(ticks)
            self.assertFalse(self.restarted(), wire)
        self.port("MSP", msp_status(False))
        self.ticks(1)
        self.assertTrue(self.restarted())

    def test_landed_with_a_dead_network_the_camera_heals_again(self):
        self.controller(1)
        self.port("MSP", msp_status(True))
        self.ticks(1)
        self.controller("u", fly=1)
        self.ticks(25)
        self.assertFalse(self.restarted())
        self.port("MSP", msp_status(False))
        self.ticks(1)
        self.assertTrue(self.restarted())

    def test_the_controllers_last_word_armed_no_restart(self):
        """The network died in the air: the station's last note is from before the take-off, and the agent, asked by
        nobody any more, says «u» or is dead. The link is bounced once, the camera never restarted."""
        (self.root / "run/uh_station").write_text("at=900\narmed=0\nstation=x\n")
        self.controller(1)
        self.set_link(rx=101)
        self.ticks(1)
        for word in ("u", None):
            self.controller(word) if word else (self.root / "run/uhagent.armed").unlink()
            self.ticks(30)
            self.assertFalse(self.restarted(), word)
        self.assertEqual(self.calls().count("ip link set eth0 down"), 1, "the bounce may bring the link back")
        self.controller(0)
        self.ticks(1)
        self.assertTrue(self.restarted(), "the controller says «disarmed»")

    def test_the_last_word_armed_without_any_station_note(self):
        self.controller(1)
        self.ticks(1)
        self.controller("u")
        self.ticks(30)
        self.assertFalse(self.restarted())
        (self.root / "run/uh_station").write_text("at=1000\narmed=0\nstation=x\n")  # a station is back: landed
        self.ticks(1)
        self.assertTrue(self.restarted())

    def test_a_pilot_at_the_controls_or_a_restart_in_the_air(self):
        self.controller("u", fly=1)
        self.ticks(30)
        self.assertFalse(self.restarted())
        self.assertIn("ip link set eth0 down", self.calls(), "it may bring the pilot back")
        self.controller("u")
        self.ticks(1)
        self.assertFalse(self.restarted(), "another agent, without the controls: nobody let them go")
        (self.root / "run/uhagent.heard").write_text("at=1000\n")
        self.ticks(1)
        self.assertTrue(self.restarted(), "his station is there and he let them go")

    def test_a_restart_in_the_air(self):
        (self.root / "etc/flying").write_text("")
        self.ticks(30)
        self.assertFalse(self.restarted())
        (self.root / "etc/flying").unlink()  # uhwg, after 600 s of silence
        self.ticks(1)
        self.assertFalse(self.restarted())
        self.controller(0)
        self.ticks(1)
        self.assertTrue(self.restarted())

    def test_disarmed_and_then_the_link_lost_with_the_flight_screen_open(self):
        """The agent says «fly=1» for ever then: the controller's «not armed» before it counts."""
        self.controller(0)
        self.set_link(rx=101)
        self.ticks(1)
        self.controller("u", fly=1)
        self.port("MSP", msp_status(False))
        self.ticks(30)
        self.assertTrue(self.restarted())

    def test_on_the_ground_or_without_a_controller_the_camera_heals(self):
        for name, word in (("disarmed", (0, 999)), ("stale, never armed here", (1, 900)), ("no controller", ("u", 999))):
            with self.subTest(name):
                for old in (self.root / "calls", self.root / "etc/netwatch.count", self.root / "run/uh.armed"):
                    old.unlink(missing_ok=True)
                self.controller(*word)
                self.ticks(24)
                self.assertTrue(self.restarted())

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
        """The link is still bounced; no restart: the update goes on the second the drone is down."""
        self.update_waits()
        self.ticks(30)
        self.assertIn("ip link set eth0 down", self.calls())
        self.assertFalse(self.restarted())

    def test_no_petter_means_a_plain_reboot(self):
        (self.root / "watchdog_pid").unlink()
        self.ticks(24)
        self.assertNotIn("kill -STOP 760", self.calls())
        self.assertEqual(self.calls()[-1], "reboot -f")


if __name__ == "__main__":
    unittest.main()
