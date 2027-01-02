"""uhguard (no station: DHCP renew, then a NOTED reboot), uhplanned and S03uhlastboot's restart reason.

2026-12-10, the owner's camera: the station was closed, uhguard restarted the network after 180 s and rebooted the
camera after 900 s. The reboot was not noted, its log line never reached the flash copy and the chip's reason read
«power-on» (SigmaStar's reboot_state reads PMPOR reg 0; the kernel's software reset sets reg 1): it looked like a
power cut or a hang 12 minutes earlier."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from two_copies.camera import heartbeat, msp_status  # noqa: E402

OVERLAY = Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay"
BIN = OVERLAY / "usr/bin"

os.environ["UH_LIB"] = str(Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay/usr/share/uhyliant/uh.sh")
STANDINS = {
    "logger": 'echo "logger $*" >>"$UHT/calls"\n',
    "kill": 'echo "kill $*" >>"$UHT/calls"\n[ "$1" = -0 ] && { [ -f "$UHT/udhcpc_alive" ]; exit $?; }\nexit 0\n',
    "reboot": 'echo "reboot $*" >>"$UHT/calls"\n',
    "sync": 'echo sync >>"$UHT/calls"\n',
    "logread": 'cat "$UHT/log"\n',
    "pidof": "exit 1\n",  # no firmware update running
    # 0x1F000C04 = PMPOR reg 1 (power stayed), 0x1F006008 = WDT reg 2; values in $UHT/reg_<address>
    "devmem": 'f="$UHT/reg_$1"\nif [ -n "$3" ]; then echo "devmem $*" >>"$UHT/calls"; printf "0x%04X\\n" "$3" >"$f"; exit 0; fi\n'
    '[ -f "$f" ] || exit 1\ncat "$f"\n',
}


@unittest.skipUnless(shutil.which("sh"), "needs sh")
class Base(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhg-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        for sub in ("bin", "pids", "etc", "pstore"):
            (self.root / sub).mkdir()
        for name, text in STANDINS.items():
            path = self.root / "bin" / name
            path.write_text("#!/bin/sh\n" + text, newline="\n")
            path.chmod(0o755)
        # uhguard calls uhplanned by name: the real one, pointed at the test folder
        planned = self.root / "bin" / "uhplanned"
        planned.write_text(f'#!/bin/sh\nexec sh "{(BIN / "uhplanned").as_posix()}" "$@"\n', newline="\n")
        planned.chmod(0o755)
        (self.root / "boot_id").write_text("b00t-1\n")
        (self.root / "log").write_text("Dec 10 15:24:47 uhguard: no station for 903 s: reboot from 192.0.2.10\n")
        (self.root / "os-release").write_text('NAME=Uhiles\nVERSION_ID="0.2.19"\n')
        (self.root / "pids" / "udhcpc.eth0.pid").write_text("847\n")
        (self.root / "udhcpc_alive").write_text("")

    def env(self):
        return dict(
            os.environ,
            UHT=str(self.root),
            PATH=f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}",
            DEV=str(self.root / "dev"),
            UHG_NOTE=str(self.root / "uh_station"),
            UHG_AGENT=str(self.root / "uhagent.heard"),
            UHG_UPTIME=str(self.root / "uptime"),
            UHG_PIDS=str(self.root / "pids"),
            UHG_STATE=str(self.root / "guard.state"),
            UHG_FLYING=str(self.root / "etc/flying"),
            UHG_KILL=str(self.root / "bin" / "kill"),
            UHPL_DIR=str(self.root / "etc"),
            UHPL_TAPE=str(self.root / "uhtape"),
            UHPL_UPTIME=str(self.root / "uptime"),
            UHPL_BOOT_ID=str(self.root / "boot_id"),
            UHLB_DIR=str(self.root / "etc"),
            UHLB_OUT=str(self.root / "lastboot.log"),
            UHLB_OS_RELEASE=str(self.root / "os-release"),
            UHLB_PSTORE=str(self.root / "pstore"),
        )

    def run_sh(self, script, *args):
        shell = os.environ.get("UHWG_SH", "sh").split()
        done = subprocess.run([*shell, str(script), *args], capture_output=True, text=True, env=self.env(), timeout=30)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done.stdout

    def calls(self):
        path = self.root / "calls"
        out = path.read_text().splitlines() if path.exists() else []
        path.unlink(missing_ok=True)
        return out

    def station(self, seen, now, armed=0):
        (self.root / "uh_station").write_text(f"at={seen}\narmed={armed}\nstation=192.0.2.10\n")
        (self.root / "uptime").write_text(f"{now}.25 100.00\n")

    def reason(self):
        text = self.run_sh(OVERLAY / "etc/init.d/S03uhlastboot", "collect")
        head = dict(line.split("=", 1) for line in text.split("\n---\n")[0].splitlines() if "=" in line)
        return head


class GuardTest(Base):
    def test_closed_station_renews_dhcp_once_and_never_takes_eth0_down(self):
        self.station(seen=1000, now=1093)
        self.run_sh(BIN / "uhguard", "tick")
        calls = self.calls()
        self.assertIn("kill -USR1 847", calls)
        self.assertFalse([c for c in calls if "ifdown" in c or "ifup" in c or "reboot" in c], calls)
        self.station(seen=1000, now=1150)
        self.run_sh(BIN / "uhguard", "tick")
        self.assertNotIn("kill -USR1 847", self.calls(), "once per absence")

    def test_fixed_address_nothing_to_renew(self):
        (self.root / "udhcpc_alive").unlink()
        self.station(seen=1000, now=1093)
        self.run_sh(BIN / "uhguard", "tick")
        self.assertNotIn("kill -USR1 847", self.calls())

    def test_armed_never_touched(self):
        self.station(seen=1000, now=2000, armed=1)
        self.run_sh(BIN / "uhguard", "tick")
        self.assertFalse([c for c in self.calls() if c.startswith(("kill -USR1", "reboot"))])

    def test_notes_of_several_stations(self):
        """The newest note says when a station was here; an armed drone in any of them is an armed drone."""
        self.station(seen=1000, now=1903)
        (self.root / "uh_station.0a1b2c3d").write_text("at=1890\narmed=0\nstation=192.0.2.11\n")
        self.run_sh(BIN / "uhguard", "tick")
        self.assertEqual([c for c in self.calls() if c.startswith(("kill -USR1", "reboot"))], [], "one is here")
        (self.root / "uh_station.0a1b2c3d").write_text("at=990\narmed=1\nstation=192.0.2.11\n")
        self.station(seen=1000, now=2400)
        self.run_sh(BIN / "uhguard", "tick")
        self.assertNotIn("reboot ", self.calls(), "armed in the other station's note")
        (self.root / "uh_station.0a1b2c3d").write_text("at=990\narmed=0\nstation=192.0.2.11\n")
        self.run_sh(BIN / "uhguard", "tick")
        self.assertIn("reboot ", self.calls())
        self.assertEqual(list(self.root.glob("uh_station*")), [])

    def test_only_a_stations_own_note_is_enough(self):
        self.station(seen=1000, now=1903)
        (self.root / "uh_station").rename(self.root / "uh_station.0a1b2c3d")
        self.run_sh(BIN / "uhguard", "tick")
        self.assertIn("reboot ", self.calls())

    def test_a_planned_restart_keeps_the_numbers_too(self):
        (self.root / "uhtape").write_text("up=1890 temp=612\n")
        self.station(seen=1000, now=1903)
        self.run_sh(BIN / "uhguard", "tick")
        self.assertIn("# tape\nup=1890 temp=612", (self.root / "etc/lastlog.txt").read_text())

    def test_the_report_says_how_much_room_the_settings_have(self):
        text = self.run_sh(OVERLAY / "etc/init.d/S03uhlastboot", "collect")
        self.assertRegex(text, r"(?m)^flash_free_kb=\d+$")

    def test_a_restart_for_the_video_names_its_reason(self):
        self.station(seen=1000, now=1100)
        self.run_sh(BIN / "uhplanned", "video", "the video service did not start for 180 s")
        text = self.run_sh(OVERLAY / "etc/init.d/S03uhlastboot", "collect")
        self.assertIn("reason=reboot", text, "a word every station knows as planned")
        self.assertIn("by=video", text)
        self.assertIn("why=the video service did not start for 180 s", text)

    def test_the_report_shows_the_numbers_from_the_flash_copy(self):
        (self.root / "etc/lastlog.txt").write_text(
            "# boot b00t-0 uptime 700.00 s\nlast log line\n# tape\nup=690 temp=655 load=120 cpu=60 fps=300 sens=30 kbps=2900 quiet=4\n"
        )
        text = self.run_sh(OVERLAY / "etc/init.d/S03uhlastboot", "collect")
        self.assertIn("Цифри камери перед перезапуском", text)
        self.assertIn("up=690 temp=655", text)
        self.assertIn("last log line", text, "the log part stays")
        self.assertEqual(text.count("# tape"), 0, "the marker is not part of the report")

    def test_reboot_is_noted_with_the_log_before_it(self):
        self.station(seen=1000, now=1903)
        self.run_sh(BIN / "uhguard", "tick")
        calls = self.calls()
        self.assertIn("reboot ", calls)
        self.assertLess(calls.index("sync"), calls.index("reboot "), "noted and synced first")
        note = (self.root / "etc/planned").read_text()
        self.assertIn("by=guard", note)
        self.assertIn("why=no station for 903 s", note)
        copy = (self.root / "etc/lastlog.txt").read_text()
        self.assertIn("no station for 903 s: reboot from x.x.x.x", copy, "the last line reaches the flash, no address")
        self.assertFalse((self.root / "uh_station").exists())

    def test_a_short_loss_or_an_armed_drone_never_reboots(self):
        self.station(seen=1000, now=1890)  # 890 s: under 15 min
        self.run_sh(BIN / "uhguard", "tick")
        self.station(seen=1000, now=2400, armed="u")  # unknown = armed
        self.run_sh(BIN / "uhguard", "tick")
        self.assertNotIn("reboot ", self.calls())

    def test_no_reboot_while_a_firmware_update_runs(self):
        pidof = self.root / "bin" / "pidof"
        pidof.write_text('#!/bin/sh\n[ "$1" = sysupgrade ] && echo 99\n', newline="\n")
        pidof.chmod(0o755)
        self.station(seen=1000, now=1903)
        self.run_sh(BIN / "uhguard", "tick")
        self.assertNotIn("reboot ", self.calls())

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

    def test_no_reboot_while_an_update_waits_for_the_landing(self):
        self.update_waits()
        self.station(seen=1000, now=1903)
        self.run_sh(BIN / "uhguard", "tick")
        self.assertNotIn("reboot ", self.calls())

    def test_3_min_without_the_note_is_no_reason_to_reboot(self):
        # 0.2.20 rebooted after 180 s; 2026-12-11: 15 min
        self.station(seen=1000, now=1183)
        self.run_sh(BIN / "uhguard", "tick")
        self.assertNotIn("reboot ", self.calls())

    def test_the_agent_hearing_the_station_counts_as_the_station(self):
        # The note over SSH stopped (20 min old) but the agent still gets the station's signed status requests.
        self.station(seen=1000, now=2200)
        (self.root / "uhagent.heard").write_text("at=2195\n")
        self.run_sh(BIN / "uhguard", "tick")
        self.assertFalse([c for c in self.calls() if c.startswith(("kill -USR1", "reboot"))])
        # The agent quiet for 15 min too: rebooted, and the age is the agent's
        self.station(seen=1000, now=3100)
        self.run_sh(BIN / "uhguard", "tick")
        self.assertIn("reboot ", self.calls())
        self.assertIn("why=no station for 905 s", (self.root / "etc/planned").read_text())

    def test_an_agent_note_from_the_future_or_garbage_is_ignored(self):
        self.station(seen=1000, now=1903)
        (self.root / "uhagent.heard").write_text("at=99999\n")
        self.run_sh(BIN / "uhguard", "tick")
        self.assertIn("reboot ", self.calls())

    def test_first_note_of_a_shutdown_wins(self):
        self.run_sh(BIN / "uhplanned", "guard", "no station for 903 s")
        self.run_sh(BIN / "uhplanned", "system", "reboot command")  # rcK → S03 stop after uhguard's reboot
        self.assertIn("by=guard", (self.root / "etc/planned").read_text())


class FlightTest(Base):
    """No station for 900 s, and its last note says «not armed» (written before the take-off, or by another station): the
    flight controller's own word, from the agent, keeps the camera from restarting in the air."""

    def controller(self, armed, at, fly=0):
        (self.root / "uhagent.armed").write_text(f"armed={armed}\nat={at}\nfly={fly}\n")

    def port(self, protocol, wire=b""):
        """The controller this start found and what its port holds: a file, so the answer is there at every look."""
        (self.root / "dev").mkdir(exist_ok=True)
        (self.root / "dev/ttyS3").write_bytes(wire)
        found = f"status=found\nport=/dev/ttyS3\nbaud=115200\nprotocol={protocol}\n"
        (self.root / "uhfc.state").write_text(found if protocol else "status=none\n")

    def asked(self):
        return (self.root / "dev/ttyS3").read_bytes().count(b"$M<\x00ee")

    def rebooted(self, now, seen=1000):
        self.station(seen=seen, now=now)
        self.run_sh(BIN / "uhguard", "tick")
        return "reboot " in self.calls()

    def test_armed_now_or_a_pilot_at_the_controls(self):
        for armed, fly in ((1, 0), ("u", 1)):
            self.controller(armed, 1999, fly)
            self.assertFalse(self.rebooted(2000), (armed, fly))

    def test_the_last_word_armed_holds_when_the_link_is_lost(self):
        """The agent reads the controller only while a station asks: seconds after the loss it says «u», or is dead."""
        self.controller(1, 1009)
        self.assertFalse(self.rebooted(1010))
        self.controller("u", 2499)
        self.assertFalse(self.rebooted(2500), "the agent lives and does not know any more")
        (self.root / "uhagent.armed").unlink()
        self.assertFalse(self.rebooted(9000), "the agent is dead")
        self.controller(0, 9009)
        self.assertTrue(self.rebooted(9010), "the controller says «disarmed»")

    def test_a_station_that_is_back_and_says_not_armed_ends_it(self):
        self.controller(1, 1009)
        self.assertFalse(self.rebooted(1010))
        self.assertFalse(self.rebooted(3000, seen=2990), "it is here")
        self.assertTrue(self.rebooted(3900, seen=2990))

    def test_on_the_ground_or_without_a_controller_the_camera_restarts(self):
        for name, word in (("disarmed", (0, 1999)), ("stale, never armed", (0, 1000)), ("no controller", ("u", 1999)), ("no agent", None)):
            with self.subTest(name):
                (self.root / "uh.armed").unlink(missing_ok=True)  # each one is a start of its own
                (self.root / "uhagent.armed").unlink(missing_ok=True)
                if word:
                    self.controller(*word)
                self.assertTrue(self.rebooted(2000))

    def test_a_restart_in_the_air_is_not_followed_by_another(self):
        (self.root / "etc/flying").write_text("")
        self.assertFalse(self.rebooted(2000))

    def test_landed_and_closed_before_the_station_wrote_it(self):
        """The station's last note is «armed», the controller's «disarmed» came after it."""
        self.station(seen=1000, now=1010, armed=1)
        self.controller(0, 1009)
        self.run_sh(BIN / "uhguard", "tick")
        self.controller("u", 2499)
        self.station(seen=1000, now=2500, armed=1)
        self.run_sh(BIN / "uhguard", "tick")
        self.assertNotIn("reboot ", self.calls(), "uhguard itself acts only on a station's «not armed»")

    def heard(self, at):
        (self.root / "uhagent.heard").write_text(f"at={at}\n")

    def test_disarmed_and_then_the_link_lost_with_the_flight_screen_open(self):
        """MSP or MAVLink: the agent says «u, fly=1» for ever after the station's PC died; the controller said «0» last."""
        self.controller(0, 1009)
        self.heard(1009)
        self.assertFalse(self.rebooted(1010))
        self.controller("u", 1019, fly=1)
        self.assertFalse(self.rebooted(1020))
        self.controller("u", 2499, fly=1)
        self.port("MSP", msp_status(False))
        self.assertTrue(self.rebooted(2500))

    def test_the_controller_silent_while_the_station_was_still_there(self):
        """Its last «not armed» is older than the pilot's last request: it says nothing about the flight that followed."""
        self.controller(0, 1009)
        self.assertFalse(self.rebooted(1010))
        self.heard(1100)
        self.controller("u", 2499, fly=1)
        self.assertFalse(self.rebooted(2500))

    def test_another_agent_after_the_link_was_lost_is_not_a_pilot_who_let_go(self):
        """CRSF: «armed» can never be asked. The new agent has no controls, and nobody is there to give them."""
        self.controller("u", 1009, fly=1)
        self.heard(1009)
        self.assertFalse(self.rebooted(1010))
        self.controller("u", 2499, fly=0)
        self.assertFalse(self.rebooted(2500))
        self.assertFalse(self.rebooted(9000), "the new agent is dead too")

    def test_the_pilot_who_let_the_controls_go_is_on_the_ground(self):
        self.controller("u", 1009, fly=1)
        self.assertFalse(self.rebooted(1010))
        self.controller("u", 1019, fly=0)
        self.heard(1019)
        self.assertFalse(self.rebooted(1020))
        self.assertTrue(self.rebooted(2500))

    def test_the_mark_of_a_restart_in_the_air_holds_after_uhwg_took_it_off(self):
        """uhwg takes its mark off after 600 s of silence; the drone may still be in the air."""
        (self.root / "etc/flying").write_text("")
        self.assertFalse(self.rebooted(1100))
        (self.root / "etc/flying").unlink()
        self.assertFalse(self.rebooted(2500))
        self.controller(0, 2509)
        self.assertTrue(self.rebooted(2510))

    # --- the controller asked right before the restart

    def test_armed_by_its_own_radio_after_the_last_not_armed(self):
        """Nobody asked the controller since: the last words are all «not armed». It is asked now, and its silence counts."""
        for name, protocol, wire in (
            ("armed", "MSP", msp_status(True)),
            ("silent", "MSP", b""),
            ("a broken answer", "MSP", msp_status(False)[:-1] + b"\0"),
            ("MAVLink armed", "MAVLink", heartbeat(True)),
            ("MAVLink silent", "MAVLink", b""),
            ("found by the agent only, and silent", "", b""),
        ):
            with self.subTest(name):
                (self.root / "uh.armed").unlink(missing_ok=True)
                self.controller(0, 1009)
                self.assertFalse(self.rebooted(1010))
                (self.root / "uhagent.armed").unlink()
                self.port(protocol, wire)
                self.assertFalse(self.rebooted(2500))
        for name, protocol, wire in (("MSP", "MSP", msp_status(False)), ("MAVLink", "MAVLink", heartbeat(False))):
            with self.subTest(name):
                self.port(protocol, wire)
                self.assertTrue(self.rebooted(2500))

    def test_never_asked_since_the_start(self):
        self.port("MSP", msp_status(True))
        self.assertFalse(self.rebooted(2500))
        self.assertEqual((self.root / "uh.armed").read_text().split("\n")[0], "1 2500", "remembered")

    def test_no_controller_or_one_that_cannot_say_it(self):
        for protocol in ("", "CRSF"):
            with self.subTest(protocol):
                self.port(protocol)
                self.assertTrue(self.rebooted(2500))
                self.assertEqual((self.root / "dev/ttyS3").read_bytes(), b"", "nothing is written to that port")

    def test_a_saved_controller_powered_after_the_start_is_asked(self):
        """The agent's state has «waiting=» then. Its word counts like a found one's; its silence is no word at all."""
        for name, protocol, wire, restarts in (
            ("armed", "MSP BTFL", msp_status(True), False),
            ("MAVLink armed", "MAVLink ArduPilot", heartbeat(True), False),
            ("not armed", "MSP BTFL", msp_status(False), True),
            ("MAVLink not armed", "MAVLink ArduPilot", heartbeat(False), True),
            ("never powered", "MSP BTFL", b"", True),
            ("cannot say it", "CRSF ", msp_status(True), True),
        ):
            with self.subTest(name):
                (self.root / "uh.armed").unlink(missing_ok=True)
                (self.root / "calls").unlink(missing_ok=True)
                self.port("", wire)
                (self.root / "uhfc.state").write_text(f"status=none\nwaiting=/dev/ttyS3 115200 {protocol}\nwaiting_rc=/dev/ttyS2 420000 CRSF\n")
                self.assertEqual(self.rebooted(2500), restarts)
                self.assertEqual(self.asked() > 0, protocol.startswith("MSP"))

    def test_asked_only_before_a_restart_and_once_a_minute(self):
        self.port("MSP")
        for now in (1010, 1093, 1890):
            self.assertFalse(self.rebooted(now))
        self.assertEqual(self.asked(), 0)
        script = f"""
        . "$UH_LIB"
        for now in 2000 2010 2050 2060 2070; do
            restart_ok "{self.root}/uh_station" $now "{self.root}/none" || echo $now
        done
        """
        shell = os.environ.get("UHWG_SH", "sh").split()
        out = subprocess.run([*shell, "-c", script], env=self.env(), capture_output=True, text=True).stdout.split()
        self.assertEqual(len(out), 5, "never")
        self.assertEqual(self.asked(), 6, "two questions, three tries each")

    def test_landed_without_a_station_the_camera_heals_again(self):
        """«Armed» is remembered; the controller, asked when a restart is due, says that it is over. Nobody else can."""
        for name, note, fly in (("its own radio", 0, 0), ("the station's last word is «armed»", 1, 0), ("the screen left open", 0, 1)):
            with self.subTest(name):
                (self.root / "uh.armed").unlink(missing_ok=True)
                self.controller(1, 1009)
                self.port("MSP", msp_status(True))
                for now in (1010, 2000):
                    self.station(seen=1000, now=now, armed=note)
                    self.run_sh(BIN / "uhguard", "tick")
                    self.controller("u", now + 499, fly=fly)
                self.port("MSP")
                self.station(seen=1000, now=2500, armed=note)
                self.run_sh(BIN / "uhguard", "tick")
                self.assertNotIn("reboot ", self.calls(), "silent: no restart")
                self.port("MSP", msp_status(False))
                self.run_sh(BIN / "uhguard", "tick")
                self.assertIn("reboot ", self.calls())

    def test_a_real_port(self):
        """An old «not armed» lies in it; the watcher leads its session, so the port must not become its terminal: the
        agent's own open port would be hung up when it ends."""
        import pty

        for armed in (True, False):
            with self.subTest(armed=armed):
                self.port("MSP")
                ours, theirs = pty.openpty()
                self.addCleanup(os.close, theirs)
                subprocess.run([shutil.which("stty"), "raw", "-echo"], stdin=theirs, check=True)
                (self.root / "dev/ttyS3").unlink()
                (self.root / "dev/ttyS3").symlink_to(os.ttyname(theirs))
                os.write(ours, msp_status(not armed) * 20)

                def controller(ours=ours, armed=armed):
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
                (self.root / "uh.armed").unlink(missing_ok=True)
                self.station(seen=1000, now=2500)
                shell = os.environ.get("UHWG_SH", "sh").split()
                subprocess.run([*shell, str(BIN / "uhguard"), "tick"], env=self.env(), start_new_session=True, timeout=30)
                self.assertEqual("reboot " in self.calls(), not armed)
                self.assertEqual(os.write(theirs, b"x"), 1, "still open for the agent")

    def test_a_file_that_could_not_be_written_is_no_flight(self):
        """/tmp was full: an empty uh.armed."""
        (self.root / "uh.armed").write_text("")
        self.assertTrue(self.rebooted(2000))

    @unittest.skipUnless(Path("/dev/full").exists(), "needs /dev/full")
    def test_a_full_tmp_loses_no_word(self):
        """No page to be had: the word is written over the old one, never into an emptied file; nothing saved at all =
        the running watcher still knows it."""
        self.controller(1, 1009)
        self.station(seen=1000, now=1010)
        script = f"""
        . "$UH_LIB"
        now() {{ in_flight "{self.root}/uh_station" $1 "{self.root}/none" && echo flight || echo ground; }}
        ln -s /dev/full "{self.root}/uh.armed"
        now 1010; rm "{self.root}/uhagent.armed"; now 2500
        """
        out = subprocess.run(["sh", "-c", script], env=self.env(), capture_output=True, text=True).stdout.split()
        self.assertEqual(out, ["flight", "flight"])
        lib = Path(os.environ["UH_LIB"]).read_text(encoding="utf-8")
        self.assertNotRegex(lib, r'[^&]>"\$(held|HELD|1/uh.armed)"', "never emptied first")


class ReasonTest(Base):
    def setUp(self):
        super().setUp()
        (self.root / "etc/image").write_text(self.md5_of_image() + "\n")

    def md5_of_image(self):
        import hashlib

        return hashlib.md5((self.root / "os-release").read_bytes()).hexdigest()

    def regs(self, power, wdt=0x0900):
        (self.root / "reg_0x1F000C04").write_text(f"0x{power:04X}\n")
        (self.root / "reg_0x1F006008").write_text(f"0x{wdt:04X}\n")

    def test_owner_camera_2026_12_10_is_uhguard_not_power(self):
        self.regs(power=0x0001)  # what the owner's camera read after uhguard's reboot
        self.run_sh(BIN / "uhplanned", "guard", "no station for 903 s")
        head = self.reason()
        self.assertEqual(head["reason"], "guard")
        self.assertEqual(head["by"], "guard")
        self.assertEqual(head["why"], "no station for 903 s")

    def test_power_cut_clears_the_chip_bit(self):
        self.regs(power=0x0000)
        self.assertEqual(self.reason()["reason"], "power-on")

    def test_power_stayed_and_nobody_planned_it_is_a_hang(self):
        self.regs(power=0x0001)
        self.assertEqual(self.reason()["reason"], "watchdog")

    def test_reboot_command(self):
        self.regs(power=0x0001)
        self.run_sh(BIN / "uhplanned", "system", "reboot command")
        self.assertEqual(self.reason()["reason"], "reboot")

    def test_new_image_after_a_warm_restart_is_an_update(self):
        self.regs(power=0x0001)
        (self.root / "etc/image").write_text("an older image\n")
        self.assertEqual(self.reason()["reason"], "update")

    def test_netwatch_first(self):
        self.regs(power=0x0001)
        (self.root / "etc/netwatch.last").write_text("dead=120\n")
        self.assertEqual(self.reason()["reason"], "netwatch")

    def test_the_last_alive_pulse_is_reported(self):
        self.regs(power=0x0001)
        (self.root / "etc/alive").write_text("boot=b00t-1 uptime=4700.12\n")
        self.run_sh(BIN / "uhplanned", "guard", "no station for 183 s")
        self.assertEqual(self.reason()["alive"], "4700.12")

    def test_start_sets_the_power_bit_and_forgets_the_note(self):
        text = (OVERLAY / "etc/init.d/S03uhlastboot").read_text()
        start = text.split("start)", 1)[1].split(";;", 1)[0]
        self.assertLess(start.index("collect >"), start.index('rm -f "$NETWATCH" "$PLANNED"'))
        self.assertLess(start.index("collect >"), start.index('devmem "$POWER_REG" 16 $((power | 1))'))
        stop = text.split("stop)", 1)[1].split(";;", 1)[0]
        self.assertIn('uhplanned system "reboot command"', stop)


if __name__ == "__main__":
    unittest.main()
