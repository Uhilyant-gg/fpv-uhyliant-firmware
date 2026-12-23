"""S97uhagent: the station's agent starts at boot from /etc/uhagent.boot, status only, with stand-in camera commands."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

INIT = Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay/etc/init.d/S97uhagent"
KEY = "00112233445566778899aabbccddeeff"
BOOT = (
    f"udp=14555\nkey={KEY}\ncontrol=2\nid=st1\nname=Станція\nport=/dev/ttyS3\nbaud=115200\nprotocol=msp\n"
    "rc_port=/dev/ttyS2\nrc_baud=420000\nrc_protocol=crsf\nfailsafe=stop\nencoder=127.0.0.1:80\nwatch=1\n"
    "fs=1500,1500\nowner=abcd\nwkey=ffee\nowner_name=Станція\n"
)

# start-stop-daemon stand-in: records its arguments and the config the agent would read at that moment.
SSD = 'echo "ssd $*" >>"$UHT/calls"\nfor a; do last=$a; done\ncp "$last" "$UHT/read.conf"\n[ -f "$UHT/ssd_fails" ] && exit 1\nexit 0\n'


@unittest.skipUnless(shutil.which("sh"), "needs sh")
class UhagentBootTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhab-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        (self.root / "bin").mkdir()
        for name, text in (("logger", 'echo "logger $*" >>"$UHT/calls"\n'), ("start-stop-daemon", SSD)):
            path = self.root / "bin" / name
            path.write_text("#!/bin/sh\n" + text, newline="\n")
            path.chmod(0o755)
        agent = self.root / "uhagent"
        agent.write_text("#!/bin/sh\nexit 0\n", newline="\n")
        agent.chmod(0o755)
        (self.root / "uptime").write_text("17.42 3.00\n")

    def boot(self, text=BOOT):
        (self.root / "uhagent.boot").write_text(text, newline="\n")

    def run_it(self, *args):
        env = dict(
            os.environ,
            UHT=str(self.root),
            PATH=f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}",
            UHAGENT_BOOT=str(self.root / "uhagent.boot"),
            UHAGENT_BIN=str(self.root / "uhagent"),
            UHAGENT_CONF=str(self.root / "boot.conf"),
            UHAGENT_PID=str(self.root / "uhagent.pid"),
            UHAGENT_SESSION=str(self.root / "session"),
            UHAGENT_UPTIME=str(self.root / "uptime"),
            UHAGENT_HELD=f"{self.root / 'uart-boot'} {self.root / 'fc-speed'}",
        )
        shell = os.environ.get("UHWG_SH", "sh").split()
        done = subprocess.run([*shell, str(INIT), *args], capture_output=True, text=True, env=env, timeout=30)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done

    def calls(self):
        path = self.root / "calls"
        return path.read_text() if path.exists() else ""

    def lines(self, name):
        return (self.root / name).read_text().splitlines()

    def test_no_agent_before_the_door_is_open(self):
        """Direct tunnels: a camera that keeps stations asks its cloud who has to go first (uhwg, the door). The start
        waits beside the boot and comes by itself; a missing uhwg is never «closed»."""
        uhwg = self.root / "bin" / "uhwg"
        uhwg.write_text(
            '#!/bin/sh\ncase "$1" in\ndoor-closed) [ -e "$UHT/closed" ] ;;\n'
            'door-wait) echo "wait $2" >>"$UHT/calls"; rm -f "$UHT/closed" ;;\nesac\n',
            newline="\n",
        )
        uhwg.chmod(0o755)
        os.environ["UHAGENT_UHWG"] = str(uhwg)
        self.addCleanup(os.environ.pop, "UHAGENT_UHWG", None)
        self.boot()
        (self.root / "closed").write_text("")
        self.run_it("start")
        for _ in range(50):
            if "ssd" in self.calls():
                break
            time.sleep(0.1)
        calls = self.calls()
        self.assertLess(calls.index("wait 30"), calls.index("ssd"), "only after the door")
        self.assertEqual(calls.count("ssd"), 1)

    def test_no_boot_file_starts_nothing(self):
        self.run_it("start")
        self.assertNotIn("ssd", self.calls())
        self.assertFalse((self.root / "session").exists())

    def test_started_status_only_whatever_the_file_says(self):
        self.boot()
        self.run_it("start")
        self.assertIn(f"-S -b -q -m -p {self.root / 'uhagent.pid'} -x {self.root / 'uhagent'} -- ", self.calls())
        conf = self.lines("read.conf")
        self.assertIn(f"key={KEY}", conf)
        self.assertEqual([x for x in conf if x.startswith("control=")], ["control=0"])
        for gone in ("port=", "baud=", "protocol=", "rc_", "fs=", "owner", "wkey="):  # the port is not held: none
            self.assertFalse([x for x in conf if x.startswith(gone)], gone)
        self.assertIn("encoder=127.0.0.1:80", conf)
        self.assertIn("id=st1", conf)
        self.assertIn("logger -t uhagent started at boot (status only)", self.calls())

    def test_the_port_only_when_this_boot_holds_it_at_that_speed(self):
        self.boot()
        (self.root / "uart-boot").write_text("/dev/ttyS2 115200\n/dev/ttyS3 115200\n")
        self.run_it("start")
        conf = self.lines("read.conf")
        self.assertIn("port=/dev/ttyS3", conf)
        self.assertIn("baud=115200", conf)
        self.assertIn("protocol=msp", conf)
        self.assertFalse([x for x in conf if x.startswith(("rc_", "fs="))])
        self.assertEqual([x for x in conf if x.startswith("control=")], ["control=0"])
        self.assertIn("port=/dev/ttyS3", self.lines("session"))

    def test_a_port_at_another_speed_or_an_odd_one_stays_out(self):
        for held, text in (
            ("/dev/ttyS3 57600\n", BOOT),
            ("/dev/ttyS3 115200\n", BOOT.replace("protocol=msp", "protocol=ltm")),
            ("/dev/tty;S3 115200\n", BOOT.replace("port=/dev/ttyS3", "port=/dev/tty;S3")),
        ):
            with self.subTest(held=held):
                (self.root / "uart-boot").write_text(held)
                (self.root / "uhagent.pid").unlink(missing_ok=True)
                self.boot(text)
                self.run_it("start")
                self.assertFalse([x for x in self.lines("read.conf") if x.startswith(("port=", "baud="))])

    def test_the_port_the_station_set_in_this_boot_counts_too(self):
        self.boot()
        (self.root / "fc-speed").write_text("/dev/ttyS3 115200\n")
        self.run_it("start")
        self.assertIn("port=/dev/ttyS3", self.lines("read.conf"))

    def test_the_session_names_the_owner_without_the_key(self):
        self.boot()
        self.run_it("start")
        session = self.lines("session")
        self.assertFalse([x for x in session if x.startswith("key=")])
        self.assertEqual(session[-2:], ["control=0", "started=17"])
        self.assertIn("owner=abcd", session)
        self.assertIn("wkey=ffee", session)
        self.assertFalse([x for x in session if x.startswith(("port=", "rc_port=", "fs="))])

    def test_the_config_copy_with_the_key_leaves(self):
        self.boot()
        self.run_it("start")
        for _ in range(100):
            if not (self.root / "boot.conf").exists():
                break
            time.sleep(0.1)
        self.assertFalse((self.root / "boot.conf").exists())

    def test_a_file_without_a_key_starts_nothing(self):
        self.boot(BOOT.replace(f"key={KEY}", "key=12"))
        self.run_it("start")
        self.assertNotIn("ssd", self.calls())

    def test_an_agent_already_running_is_left(self):
        self.boot()
        pid = self.root / "uhagent.pid"
        shell = os.environ.get("UHWG_SH", "sh").split()
        # The pid as the shell sees it (a sleeper started by the same kind of shell).
        subprocess.run([*shell, "-c", f'sleep 30 </dev/null >/dev/null 2>&1 & echo $! >"{pid.as_posix()}"'], timeout=10)
        self.addCleanup(subprocess.run, [*shell, "-c", f'kill $(cat "{pid.as_posix()}") 2>/dev/null'], timeout=10)
        self.run_it("start")
        self.assertNotIn("ssd", self.calls())

    def test_a_failed_start_leaves_no_session(self):
        self.boot()
        (self.root / "ssd_fails").touch()
        self.run_it("start")
        self.assertFalse((self.root / "session").exists())

    def test_stop_does_nothing(self):
        self.boot()
        self.run_it("stop")
        self.assertEqual(self.calls(), "")


if __name__ == "__main__":
    unittest.main()
