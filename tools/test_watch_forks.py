"""How many processes our four watchers start per look (bench 2.1.49, 2026-12-23: the camera started 56-72 processes a
second in every state, and uhwbwatch, `uhwg watch`, `uhssh watch` and uhkeep were where most of them came from).

Measured the way the bench did: the `processes` counter of /proc/stat (every fork of the machine), around N looks of
the watcher's real `watch` loop (UH…_LOOKS = that many looks without the wait) in the steady state: the video runs,
the tunnel gets the hub's heartbeat, every watcher lives. The stand-in programs use only the shell's own commands, so
each is one process, as the real one is. The count of a short run is taken from the count of a long one (the start and
the first looks drop out) and the smallest of three runs is used (other processes of the machine only add).
The limits are a fifth of what the code of 2.1.49 started in the same test, or less.

UH_FORKS_BIN = another directory of the scripts (to measure an older copy), UH_FORKS_SHOW=1 prints the numbers.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

OVERLAY = Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay"
BIN = Path(os.environ.get("UH_FORKS_BIN") or OVERLAY / "usr/bin")
os.environ["UH_LIB"] = str(OVERLAY / "usr/share/uhyliant/uh.sh")
SHELL = os.environ.get("UHWG_SH", "sh").split()
SHORT, LONG, RUNS = 20, 70, 3
HUB = "H" * 43 + "="
STATION = "1" * 43 + "="

# Processes per look that the code of 2.1.49 started in this very test (dash, a quiet machine; uhwg: the mean of five
# turns), and the most the code may start now: a fifth of that or less. Measured now: 1.12, 5.0, 6.0, 1.0 and 0.
WAS = {"uhwbwatch": 24.0, "uhwg": 41.6, "uhwg-stations": 53.6, "uhssh": 8.0, "uhkeep": 11.0}
LIMIT = {"uhwbwatch": 2.5, "uhwg": 7.5, "uhwg-stations": 9.5, "uhssh": 1.5, "uhkeep": 1.0}


def started() -> int:
    with open("/proc/stat") as stat:
        for line in stat:
            if line.startswith("processes "):
                return int(line.split()[1])
    raise OSError("no processes line")


@unittest.skipUnless(sys.platform.startswith("linux") and Path("/proc/stat").exists(), "needs Linux's /proc/stat")
class Base(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhforks-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        (self.root / "bin").mkdir()
        self.env = dict(os.environ, UHT=str(self.root), PATH=f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}")

    def stub(self, name, text=""):
        path = self.root / "bin" / name
        path.write_text("#!/bin/sh\n" + text, newline="\n")
        path.chmod(0o755)

    def put(self, name, text=""):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, newline="\n")
        return path

    def text(self, name):
        path = self.root / name
        return path.read_text() if path.exists() else ""

    def watch(self, script, looks_var, looks, *args):
        """The watcher's real loop, that many looks -> the processes the machine started meanwhile."""
        before = started()
        done = subprocess.run(
            [*SHELL, str(BIN / script), *args],
            env=dict(self.env, **{looks_var: str(looks)}),
            capture_output=True,
            text=True,
            timeout=300,
        )
        after = started()
        self.assertEqual(done.returncode, 0, done.stderr)
        return after - before

    def per_look(self, name, script, looks_var, prepare, *args, check=None):
        """Processes per look. On a machine busy with something else (which only adds) the three runs are made again,
        up to seven times, while the count is over the limit: the smallest of all of them counts."""
        counts = {}
        for again in range(8):
            for looks in (LONG, SHORT):
                for _ in range(RUNS):
                    prepare()
                    count = self.watch(script, looks_var, looks, *args)
                    counts[looks] = min(count, counts.get(looks, count))
                    if check:
                        check(looks)
            got = (counts[LONG] - counts[SHORT]) / (LONG - SHORT)
            if got <= LIMIT[name] or os.environ.get("UH_FORKS_BIN"):
                break
            time.sleep(1)
        return got

    def limit(self, name, got, how=""):
        if os.environ.get("UH_FORKS_SHOW"):
            print(f"\nFORKS {name}: {got:.2f} per look{how} (2.1.49: {WAS[name]}, limit {LIMIT[name]})", file=sys.stderr)
        self.assertLessEqual(LIMIT[name] * 5, WAS[name], "the limit is a fifth of the old count or less")
        if got > LIMIT[name]:
            # The counter is the whole machine's. Over the limit after all the runs: is it the machine? Two seconds
            # with nothing of ours running tell: a runner that starts processes by itself all the time cannot count.
            before = started()
            time.sleep(2)
            noise = started() - before
            if noise >= 2:
                self.skipTest(f"{name}: {got:.2f} per look counted, but the machine itself starts {noise / 2:.0f} a second")
        self.assertLessEqual(got, LIMIT[name], f"{name} starts {got:.2f} processes per look, 2.1.49 started {WAS[name]}")


class Video(Base):
    """uhwbwatch: the video service runs and the encoder delivers frames."""

    def setUp(self):
        super().setUp()
        awk = shutil.which("awk")
        self.stub("logger", 'echo "logger $*" >>"$UHT/calls"\n')
        self.stub("uhplanned", 'echo "uhplanned $*" >>"$UHT/calls"\n')
        self.stub("reboot", 'echo "reboot $*" >>"$UHT/calls"\n')
        # the service's process 4242 (and no firmware update) while run_waybeam is there
        self.stub("pidof", 'case "$1" in waybeam) [ -f "$UHT/run_waybeam" ] && { echo 4242; exit 0; } ;; esac\nexit 1\n')
        self.stub(
            "S95waybeam",
            'echo "init $*" >>"$UHT/calls"\n[ -f "$UHT/starts_ok" ] || exit 0\n'
            ': >"$UHT/run_waybeam"\nmkdir -p "$UHT/proc/4242"\necho waybeam >"$UHT/proc/4242/comm"\nexit 0\n',
        )
        # awk itself, counted (one per look); at look number «dies» (a file) the service dies, or (pid_reused) its pid
        # is another program's from then on
        self.stub(
            "awk",
            'n=0\n[ -f "$UHT/awk_calls" ] && read -r n <"$UHT/awk_calls"\nn=$((n + 1))\necho "$n" >"$UHT/awk_calls"\n'
            'd=\n[ -f "$UHT/dies" ] && read -r d <"$UHT/dies"\n'
            'if [ "$n" = "$d" ]; then\n\trm -f "$UHT/run_waybeam"\n'
            '\tif [ -f "$UHT/pid_reused" ]; then echo sh >"$UHT/proc/4242/comm"; else rm -rf "$UHT/proc/4242"; fi\nfi\n'
            f'exec {awk} "$@"\n',
        )
        self.env.update(
            UHWB_RUN=str(self.root / "run"),
            UHWB_DIR=str(self.root / "etc"),
            UHWB_INIT=str(self.root / "bin/S95waybeam"),
            UHWB_LOG=str(self.root / "waybeam.log"),
            UHWB_UPTIME=str(self.root / "uptime"),
            UHWB_VENC=str(self.root / "mi_venc0"),
            UHWB_PROC=str(self.root / "proc"),
        )
        self.prepare()

    def prepare(self, fps="30.00", running=True):
        for name in ("run", "etc", "proc"):
            shutil.rmtree(self.root / name, True)
            (self.root / name).mkdir()
        for name in ("calls", "awk_calls", "run_waybeam", "dies", "starts_ok", "pid_reused"):
            (self.root / name).unlink(missing_ok=True)
        self.put("uptime", "1000.00 1.00\n")
        self.put("waybeam.log", "venc: started\n")
        self.put(
            "mi_venc0",
            "  ChnId  Width Height  CODEC  Profile\n      0   1280    720   H265        0\n"
            f"  ChnId  State  Fps_1s  kbps  Fps10s  kbps\n      0      1  {fps}  1065  {fps}  1070\n",
        )
        if running:
            self.put("run_waybeam")
            self.put("proc/4242/comm", "waybeam\n")

    def state(self):
        return dict(line.split("=", 1) for line in self.text("run/uhwbwatch.state").splitlines())

    def calls(self, start):
        return [c for c in self.text("calls").splitlines() if c.startswith(start)]

    def test_forks_per_look(self):
        def check(looks):
            self.assertEqual(self.text("awk_calls").strip(), str(looks), "one look at the encoder's frames per look")
            self.assertEqual(self.calls("init"), [])
            self.assertEqual(self.state()["restarts"], "0")

        self.limit("uhwbwatch", self.per_look("uhwbwatch", "uhwbwatch", "UHWB_LOOKS", self.prepare, check=check))

    def test_watch_starts_a_dead_service_as_fast_as_before(self):
        """The service dies at look 15, between two looks that ask no pidof: seen at once, started at the second look
        without it (DOWN_S = 2), once."""
        self.put("dies", "15\n")
        self.put("starts_ok")
        self.watch("uhwbwatch", "UHWB_LOOKS", 16)
        self.assertEqual(self.calls("init"), ["init start"])
        self.assertIn("the video service is gone (2 s)", self.text("calls"))
        self.assertEqual(self.state()["restarts"], "1")
        self.prepare()
        self.put("dies", "15\n")
        self.put("starts_ok")
        self.watch("uhwbwatch", "UHWB_LOOKS", 15)
        self.assertEqual(self.calls("init"), [], "one missed look is no death")
        self.assertEqual(self.state()["down"], "1")

    def test_watch_restarts_a_frozen_encoder_as_before(self):
        """The process lives, no frames: restarted after FROZEN_AGE_S + FROZEN_S looks of the same processes, once."""
        self.prepare(fps="0.00")
        self.put("starts_ok")
        self.watch("uhwbwatch", "UHWB_LOOKS", 32)
        self.assertEqual(self.calls("init"), [], "25 s of age and 8 s without frames are not over")
        self.prepare(fps="0.00")
        self.put("starts_ok")
        self.watch("uhwbwatch", "UHWB_LOOKS", 40)
        self.assertEqual(self.calls("init"), ["init restart"])
        self.assertEqual(self.state()["frozen_restarts"], "1")

    def test_watch_takes_no_other_program_for_the_service(self):
        """The service's pid is another program's at look 15: that is no video service, it is started again."""
        self.put("dies", "15\n")
        self.put("pid_reused")
        self.put("starts_ok")
        self.watch("uhwbwatch", "UHWB_LOOKS", 16)
        self.assertEqual(self.calls("init"), ["init start"])


class Tunnel(Base):
    """uhwg watch: the link is up and the hub's heartbeat comes (the bytes received grow at every turn)."""

    CONF = f"address=10.47.1.5/16\nallowed=10.47.0.0/16\nhub_key={HUB}\nendpoint=192.0.2.1:51847\nkeepalive=15\n" \
        "listen=51848\nmeet=https://meet.invalid\nmeet_hub=" + "ab" * 16 + "\n"

    def setUp(self):
        super().setUp()
        self.stub("logger", 'echo "logger $*" >>"$UHT/calls"\n')
        self.stub("modprobe")
        self.stub("curl", 'echo "curl" >>"$UHT/calls"\nexit 0\n')
        # the hub's bytes grow by 100 at every look of them; its last handshake is old (the clock of a camera that
        # just started is wrong): the heartbeat alone says the link lives
        self.stub(
            "wg",
            'case "$1 $3" in\n"show transfer")\n\tn=0\n\t[ -f "$UHT/rx" ] && read -r n <"$UHT/rx"\n\tn=$((n + 100))\n'
            f'\techo "$n" >"$UHT/rx"\n\techo "{HUB}\t$n\t20"\n\techo "{STATION}\t5\t6"\n\t;;\n'
            f'"show latest-handshakes") echo "{HUB}\t1"; echo "{STATION}\t1" ;;\n'
            '"pubkey ") read -r x; echo "CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC=" ;;\n'
            '"set "*) echo "wg $*" >>"$UHT/calls" ;;\nesac\nexit 0\n',
        )
        self.stub(
            "ip",
            'case "$*" in\n"-o address show scope global")\n'
            '\techo "2: eth0    inet 192.168.1.50/24 brd 192.168.1.255 scope global eth0 valid_lft forever"\n'
            '\techo "2: eth0    inet6 2001:db8::50/64 scope global dynamic  valid_lft 86000sec"\n'
            '\techo "5: wg0    inet 10.47.1.5/16 scope global wg0 valid_lft forever"\n\t;;\n'
            '"-6 -o address show scope global") echo "2: eth0    inet6 2001:db8::50/64 scope global dynamic" ;;\n'
            '"route show default") echo "default via 192.168.1.1 dev eth0 " ;;\n'
            '"-6 route show default") echo "default via fe80::1 dev eth0  metric 1024  expires 1700sec" ;;\n'
            "esac\nexit 0\n",
        )
        self.env.update(UHWG_ROOT=str(self.root), UHWG_CLOCK=str(self.root / "clock"))
        self.stations = False
        self.flown = False

    def prepare(self):
        for name in ("etc", "var", "sys", "tmp"):
            shutil.rmtree(self.root / name, True)
        for name in ("calls", "rx"):
            (self.root / name).unlink(missing_ok=True)
        self.put("etc/uhyliant/wg.conf", self.CONF)
        self.put("etc/uhyliant/wg.key", "private\n")
        self.put("etc/uhyliant/meet.token", "0123456789abcdef0123456789abcdef0123456789abcdef")
        self.put("etc/network/interfaces", "auto eth0\niface eth0 inet dhcp\n")
        self.put("sys/class/net/eth0/carrier", "1\n")
        (self.root / "sys/class/net/wg0").mkdir(parents=True)
        (self.root / "var/run").mkdir(parents=True)
        (self.root / "tmp").mkdir()
        if self.stations:
            # a station of the group known directly, the camera's cloud pass and a fresh «not armed» note
            self.put("etc/uhyliant/wg.peers", f"{STATION} 10.47.2.1/32 {'a1' * 16} 198.51.100.7:51847\n")
            self.put("etc/uhyliant/cloud.token", "p" * 40)
            self.put("tmp/uh_station.0a1b2c3d", f"at={self.clock}\narmed=0\nstation=192.168.1.20\n")
        if self.flown:
            # the drone is armed: this flight's mark, the agent's word and the station's note say so
            self.put("etc/uhyliant/flying", "")
            self.put("tmp/uhagent.armed", f"armed=1\nat={self.clock}\nfly=1\n")
            self.put("tmp/uh_station.0a1b2c3d", f"at={self.clock}\narmed=1\nstation=192.168.1.20\n")

    def per_second(self, name):
        """A turn of an ordinary second, and of every fifth one (the camera's own record is looked at)."""
        got = {}
        for clock in (1003, 1005):
            self.clock = clock
            self.put("clock", f"{clock}\n")

            def check(looks):
                # (with stations: once more at the start, for the stations' own bytes)
                self.assertEqual(self.text("rx").strip(), str((looks + self.stations) * 100), "the bytes read once per turn")
                self.assertTrue(self.text("var/run/uhwg.rx").strip().endswith(" 0"), "the hub is not lost")
                self.assertEqual([c for c in self.text("calls").splitlines() if "changed" in c or "cable" in c], [])

            got[clock] = self.per_look(name, "uhwg", "UHWG_LOOKS", self.prepare, "watch", check=check)
        self.limit(name, (4 * got[1003] + got[1005]) / 5, f" ({got[1003]:.2f} in four turns of five, {got[1005]:.2f} in one)")

    def test_forks_per_look(self):
        self.per_second("uhwg")

    def test_forks_per_look_with_stations(self):
        self.stations = True
        self.per_second("uhwg-stations")

    def test_forks_per_look_in_flight(self):
        """The turns of a flight cost no more than those on the ground: the mark, the notes and the mailbox's pace
        are read without a process of their own."""
        self.stations = self.flown = True
        self.per_second("uhwg-stations")
        self.assertTrue((self.root / "etc/uhyliant/flying").exists(), "the mark stays while armed")

    def test_watch_still_sees_the_hub_lost_after_lost_s(self):
        """The heartbeat stops: lost at the second turn without new bytes (LOST_S = 2), as before; the camera's own
        new address is seen at the next turn."""
        self.clock = 1003
        self.prepare()
        clock = 1000
        for _ in range(4):  # the heartbeat comes
            clock += 1
            self.put("clock", f"{clock}\n")
            self.watch("uhwg", "UHWG_LOOKS", 1, "watch")
        self.assertTrue(self.text("var/run/uhwg.rx").strip().endswith(" 0"))
        self.stub("wg", f'case "$1 $3" in\n"show transfer") echo "{HUB}\t400\t20" ;;\n'
                  f'"show latest-handshakes") echo "{HUB}\t1" ;;\nesac\nexit 0\n')
        self.put("clock", f"{clock + 1}\n")
        self.watch("uhwg", "UHWG_LOOKS", 1, "watch")
        self.assertTrue(self.text("var/run/uhwg.rx").strip().endswith(" 0"), "one second without bytes is no loss")
        self.put("clock", f"{clock + 2}\n")
        self.watch("uhwg", "UHWG_LOOKS", 1, "watch")
        self.assertTrue(self.text("var/run/uhwg.rx").strip().endswith(f" {clock + 2}"), self.text("var/run/uhwg.rx"))
        # another gateway under the camera: seen at the next turn
        self.stub("ip", 'case "$*" in\n"route show default") echo "default via 192.168.8.1 dev eth0 " ;;\nesac\nexit 0\n')
        self.watch("uhwg", "UHWG_LOOKS", 1, "watch")
        self.assertIn("own address or route changed", self.text("calls"))


    def test_no_network_then_a_network_kicks_too(self):
        """Review 2026-12-23, S4: with no global address and no default route the network's signature is empty text
        (it was a checksum, never empty): the network coming must still be «own address or route changed» and a kick."""
        self.clock = 1003
        self.prepare()
        full = (self.root / "bin/ip").read_text()
        self.stub("ip", "exit 0\n")  # nothing: no address, no route
        clock = 1000
        for _ in range(3):
            clock += 1
            self.put("clock", f"{clock}\n")
            self.watch("uhwg", "UHWG_LOOKS", 1, "watch")
        self.assertNotIn("own address or route changed", self.text("calls") if (self.root / "calls").exists() else "")
        (self.root / "bin/ip").write_text(full, newline="\n")  # the network is there
        self.put("clock", f"{clock + 1}\n")
        self.watch("uhwg", "UHWG_LOOKS", 1, "watch")
        self.assertIn("own address or route changed", self.text("calls"))
        said = self.text("calls").count("own address or route changed")
        self.put("clock", f"{clock + 2}\n")
        self.watch("uhwg", "UHWG_LOOKS", 1, "watch")
        self.assertEqual(self.text("calls").count("own address or route changed"), said, "the same network: once")


class Ssh(Base):
    """uhssh watch: the addresses stay as they are."""

    def setUp(self):
        super().setUp()
        self.stub(
            "ip",
            'n=0\n[ -f "$UHT/ip_calls" ] && read -r n <"$UHT/ip_calls"\necho "$((n + 1))" >"$UHT/ip_calls"\n'
            'echo "1: lo    inet 127.0.0.1/8 scope host lo valid_lft forever preferred_lft forever"\n'
            'echo "2: eth0    inet 192.168.1.50/24 brd 192.168.1.255 scope global eth0 valid_lft 86000sec"\n'
            'echo "3: wlan0    inet 192.168.43.20/24 brd 192.168.43.255 scope global wlan0 valid_lft forever"\n'
            'echo "5: wg0    inet 10.47.1.5/16 scope global wg0 valid_lft forever preferred_lft forever"\n',
        )
        self.stub("logger", 'echo "logger $*" >>"$UHT/calls"\n')
        self.stub("restart", 'echo restart >>"$UHT/calls"\n')
        self.env.update(
            UHSSH_EVERYWHERE=str(self.root / "ssh_everywhere"), UHSSH_RESTART=str(self.root / "bin/restart")
        )

    def prepare(self):
        for name in ("calls", "ip_calls"):
            (self.root / name).unlink(missing_ok=True)

    def test_forks_per_look(self):
        def check(looks):
            self.assertEqual(self.text("ip_calls").strip(), str(looks + 1), "the addresses read once per look")
            self.assertEqual(self.text("calls"), "", "nothing changed: nothing restarted")

        self.limit("uhssh", self.per_look("uhssh", "uhssh", "UHSSH_LOOKS", self.prepare, "watch", check=check))


class Keep(Base):
    """uhkeep: every watcher lives."""

    NAMES = {"uhnetwatch": 21, "uhguard": 22, "uhwbwatch": 23, "uhlastlog": 24}

    def setUp(self):
        super().setUp()
        self.stub("logger", 'echo "logger $*" >>"$UHT/calls"\n')
        # a watcher's pid while its run_<name> is there (never a firmware update)
        self.stub(
            "pidof",
            'echo "pidof $1" >>"$UHT/asked"\n[ -f "$UHT/run_$1" ] || exit 1\nread -r p <"$UHT/run_$1"\necho "$p"\n',
        )
        # a start brings the watcher back; the start of uhguard takes uhnetwatch away (test below)
        self.stub(
            "start-stop-daemon",
            'echo "ssd $*" >>"$UHT/calls"\nfor name; do :; done\nname=${name##*/}\n'
            'case "$name" in\nuhguard) [ -f "$UHT/guard_kills" ] && rm -rf "$UHT/run_uhnetwatch" "$UHT/proc/21" ;;\nesac\n'
            'case "$name" in\nuhnetwatch) p=31 ;;\nuhguard) p=32 ;;\n*) exit 0 ;;\nesac\n'
            'echo "$p" >"$UHT/run_$name"\nmkdir -p "$UHT/proc/$p"\necho "$name" >"$UHT/proc/$p/comm"\n',
        )
        self.stub("S50dropbear", 'echo "dropbear $*" >>"$UHT/calls"\n')
        self.env.update(
            UHKP_RUN=str(self.root / "run"),
            UHKP_PIDS=str(self.root / "run"),
            UHKP_PROC=str(self.root / "proc"),
            UHKP_DROPBEAR=str(self.root / "bin/S50dropbear"),
        )
        self.prepare()

    def prepare(self):
        for name in ("run", "proc"):
            shutil.rmtree(self.root / name, True)
            (self.root / name).mkdir()
        for name in ("calls", "asked", "guard_kills", *(f"run_{n}" for n in self.NAMES)):
            (self.root / name).unlink(missing_ok=True)
        for name, pid in self.NAMES.items():
            self.put(f"run_{name}", f"{pid}\n")
            self.put(f"proc/{pid}/comm", f"{name}\n")
        for name, pid, line in (
            ("uhwg-watch", 11, "/bin/sh\0/usr/bin/uhwg\0watch\0"),
            ("uhssh", 12, "/bin/sh\0/usr/bin/uhssh\0watch\0"),
            ("dropbear", 13, "dropbear\0-R\0"),
        ):
            self.put(f"run/{name}.pid", f"{pid}\n")
            self.put(f"proc/{pid}/cmdline", line)

    def calls(self, start):
        return [c for c in self.text("calls").splitlines() if c.startswith(start)]

    def test_forks_per_look(self):
        check = lambda looks: self.assertEqual(self.calls(""), [])  # noqa: E731
        self.limit("uhkeep", self.per_look("uhkeep", "uhkeep", "UHKP_LOOKS", self.prepare, check=check))

    def test_watch_restarts_a_dead_watcher_at_the_second_look(self):
        """A watcher whose pid was found before dies (the start of uhguard takes uhnetwatch away here, at look 2): the
        remembered pid is not taken for it, it is started at the second look without it, once."""
        (self.root / "run_uhguard").unlink()
        shutil.rmtree(self.root / "proc/22")
        self.put("guard_kills")
        self.watch("uhkeep", "UHKP_LOOKS", 3)
        self.assertEqual([c.split("/")[-1] for c in self.calls("ssd")], ["uhguard"], "uhnetwatch: gone at one look only")
        self.prepare()
        (self.root / "run_uhguard").unlink()
        shutil.rmtree(self.root / "proc/22")
        self.put("guard_kills")
        self.watch("uhkeep", "UHKP_LOOKS", 8)
        self.assertEqual([c.split("/")[-1] for c in self.calls("ssd")], ["uhguard", "uhnetwatch"])

    def test_watch_takes_no_other_program_for_a_watcher(self):
        """The pid file's process is another program now (the pid went to it): started again at the second look."""
        self.put("proc/11/cmdline", "/bin/sh\0/usr/bin/uhusb\0")
        self.put("proc/23/comm", "sh\n")  # the pid pidof gives for uhwbwatch has another name in /proc: pidof decides
        self.watch("uhkeep", "UHKP_LOOKS", 2)
        self.assertEqual(len([c for c in self.calls("ssd") if "uhwg watch" in c]), 1)
        self.assertEqual([c for c in self.calls("ssd") if "uhwbwatch" in c], [], "pidof still finds it")


if __name__ == "__main__":
    unittest.main()
