"""uhkeep (our own watchers started again when they die), uhtime (internet time in the background) and post-build.sh."""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

BASE = Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base"
OVERLAY = BASE / "overlay"
os.environ["UH_LIB"] = str(OVERLAY / "usr/share/uhyliant/uh.sh")
SHELL = os.environ.get("UHWG_SH", "sh").split()
NAMES = ("uhnetwatch", "uhguard", "uhwbwatch", "uhlastlog")


@unittest.skipUnless(shutil.which("sh"), "needs sh")
class Base(unittest.TestCase):
    STANDINS = {
        "logger": 'echo "logger $*" >>"$UHT/calls"\n',
        "pidof": 'for n in "$@"; do [ -f "$UHT/run_$n" ] && { echo 1; exit 0; }; done\nexit 1\n',
        "start-stop-daemon": 'echo "ssd $*" >>"$UHT/calls"\n',
        "S50dropbear": 'echo "dropbear $*" >>"$UHT/calls"\n',
        "sleep": 'echo "sleep $*" >>"$UHT/calls"\n',
        "timeout": 'shift 3\nexec "$@"\n',
        "ntpd": 'echo "ntpd $*" >>"$UHT/calls"\nn=$(cat "$UHT/ntp_fails" 2>/dev/null || echo 0)\n'
        '[ "$n" -gt 0 ] && { echo $((n - 1)) >"$UHT/ntp_fails"; exit 1; }\nexit 0\n',
    }

    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhkp-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        for sub in ("bin", "run", "proc"):
            (self.root / sub).mkdir()
        for name, text in self.STANDINS.items():
            path = self.root / "bin" / name
            path.write_text("#!/bin/sh\n" + text, newline="\n")
            path.chmod(0o755)

    def run_it(self, script, *args):
        env = dict(
            os.environ,
            UHT=str(self.root),
            PATH=f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}",
            UHKP_RUN=str(self.root / "run"),
            UHKP_PIDS=str(self.root / "run"),
            UHKP_PROC=str(self.root / "proc"),
            UHKP_DROPBEAR=str(self.root / "bin/S50dropbear"),
            UHTM_RUN=str(self.root / "run"),
            UHTM_WAIT="0",  # busybox takes its own sleep, not our stand-in
        )
        done = subprocess.run([*SHELL, str(OVERLAY / script), *args], capture_output=True, text=True, env=env, timeout=30)
        self.assertEqual(done.returncode, 0, done.stderr)

    def calls(self, start=""):
        path = self.root / "calls"
        lines = path.read_text().splitlines() if path.exists() else []
        return [x for x in lines if x.startswith(start)]


class Keep(Base):
    def setUp(self):
        super().setUp()
        for name in NAMES:
            (self.root / f"run_{name}").touch()
        for name, pid, line in (
            ("uhwg-watch", 11, "/bin/sh\0/usr/bin/uhwg\0watch\0"),
            ("uhssh", 12, "/bin/sh\0/usr/bin/uhssh\0watch\0"),
            ("dropbear", 13, "dropbear\0-R\0"),
        ):
            (self.root / "run" / f"{name}.pid").write_text(f"{pid}\n")
            (self.root / "proc" / str(pid)).mkdir()
            (self.root / "proc" / str(pid) / "cmdline").write_text(line)

    def tick(self, times=1):
        for _ in range(times):
            self.run_it("usr/bin/uhkeep", "tick")

    def test_all_alive_nothing_is_started(self):
        self.tick(4)
        self.assertEqual(self.calls(), [])

    def test_a_dead_watcher_is_started_again_at_the_second_look(self):
        for name in NAMES:
            (self.root / f"run_{name}").unlink()
            self.tick()
            self.assertEqual([c for c in self.calls("ssd") if name in c], [], "a restart of it may be under way")
            self.tick()
            self.assertEqual([c for c in self.calls("ssd") if name in c], [f"ssd -S -b -q -x /usr/bin/{name}"])
            (self.root / f"run_{name}").touch()

    def test_the_tunnels_watcher_comes_back_without_touching_the_tunnel(self):
        (self.root / "proc/11/cmdline").write_text("something else\0")  # its pid went to another program
        self.tick(2)
        started = self.calls("ssd")
        self.assertEqual(len(started), 1)
        self.assertTrue(started[0].endswith("uhwg-watch.pid -x /bin/sh -- /usr/bin/uhwg watch"), started)

    def test_ssh_comes_back(self):
        shutil.rmtree(self.root / "proc/12")
        shutil.rmtree(self.root / "proc/13")
        self.tick(2)
        self.assertTrue(any(c.endswith("/usr/bin/uhssh watch") for c in self.calls("ssd")))
        self.assertEqual(self.calls("dropbear"), ["dropbear start"])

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
        for held in (False, True):
            self.update_waits(held)
            (self.root / "run_uhguard").unlink(missing_ok=True)
            self.tick(4)
            self.assertEqual(bool(self.calls("ssd")), held)

    def test_not_during_an_update_nor_by_hand(self):
        (self.root / "run_uhguard").unlink()
        (self.root / "run_sysupgrade").touch()
        self.tick(4)
        (self.root / "run_sysupgrade").unlink()
        (self.root / "run/uhkeep.off").touch()
        self.tick(4)
        self.assertEqual(self.calls("ssd"), [])


class Time(Base):
    def test_asked_in_the_background_until_it_answers_then_never_again(self):
        self.run_it("usr/bin/uhtime", "start")
        self.assertEqual(self.calls(), [
            f"ssd -S -b -q -m -p {self.root}/run/uhtime.pid -x /bin/sh -- /usr/bin/uhtime run",
        ], "the caller waits for nothing")
        (self.root / "ntp_fails").write_text("3\n")
        self.run_it("usr/bin/uhtime", "run")
        self.assertEqual(len(self.calls("ntpd")), 4)
        (self.root / "calls").unlink()
        self.run_it("usr/bin/uhtime", "start")
        self.run_it("usr/bin/uhtime", "run")
        self.assertEqual(self.calls(), [], "once a boot")

    def test_the_address_hook_does_not_wait(self):
        hook = (OVERLAY / "usr/share/udhcpc/default.script.d/uhwg").read_text()
        self.assertIn("uhtime start", hook)


DEFAULT_SCRIPT = """#!/bin/sh
case "$1" in
\trenew|bound)
\t\tresolv_update add
\t\t# ntpd -q looks self-limiting and is not
\t\ttimeout -k 2 10 ntpd -q -N -n
\t\t;;
esac
HOOK_DIR="$0.d"
exit 0
"""


class PostBuild(unittest.TestCase):
    """post-build.sh over a small stand-in for the image's folder."""

    def setUp(self):
        self.t = Path(tempfile.mkdtemp(prefix="uhpb-"))
        self.addCleanup(shutil.rmtree, self.t, True)
        shutil.copytree(OVERLAY, self.t, dirs_exist_ok=True)
        (self.t / "usr/lib").mkdir(parents=True)
        (self.t / "usr/lib/os-release").write_text('NAME=OpenIPC\nPRETTY_NAME="x"\nBUILD_OPTION=uhyliant\n')
        (self.t / "etc/shells").write_text("/bin/sh\n")
        (self.t / "usr/share/udhcpc/default.script").write_text(DEFAULT_SCRIPT)
        (self.t / "etc/init.d/S95waybeam").write_text('start() {\n\t"$DAEMON_PATH" > "$LOG_PATH" 2>&1 &\n}\n')
        keys = {
            "outgoing": ("enabled", "server", "audioPort", "connectedUdp", "maxPayloadSize"),
            "discovery": ("enabled",), "snapshot": ("enabled", "quality"), "record": ("enabled",),
            "video0": ("size", "fps", "bitrate", "gopSize", "resilience", "qpDelta"), "system": ("webPort",),
            "audio": ("enabled", "codec", "sampleRate", "channels", "mute", "volume"),
        }
        (self.t / "etc/waybeam.json").write_text(json.dumps({s: dict.fromkeys(k, 0) for s, k in keys.items()}))
        # OpenIPC's /init and sysupgrade: the two places that ask uhupgrade first (two copies of the firmware)
        (self.t / "usr/sbin").mkdir(parents=True, exist_ok=True)
        (self.t / "init").write_text(
            "#!/bin/sh\nif true; then\n\t\tgrep -q 'nand' /proc/cmdline || ! flash_aliased || aliased=true\nfi\n"
        )
        (self.t / "usr/sbin/sysupgrade").write_text("#!/bin/sh\necho OpenIPC\n")
        for path in self.t.rglob("*"):
            if path.is_file():
                path.chmod(0o644)

    def build(self):
        return subprocess.run(["sh", str(BASE / "post-build.sh"), str(self.t)], capture_output=True, text=True, timeout=60)

    def test_no_wait_for_time_and_every_script_of_ours_runs(self):
        done = self.build()
        self.assertEqual(done.returncode, 0, done.stderr)
        script = (self.t / "usr/share/udhcpc/default.script").read_text()
        code = [x for x in script.splitlines() if not x.strip().startswith("#")]
        self.assertFalse([x for x in code if "ntpd" in x])
        self.assertEqual(subprocess.run(["sh", "-n", str(self.t / "usr/share/udhcpc/default.script")]).returncode, 0)
        self.assertIn('>>"$LOG_PATH"', (self.t / "etc/init.d/S95waybeam").read_text())
        ours = [p.relative_to(OVERLAY) for p in OVERLAY.rglob("*") if p.is_file()]
        for rel in ours:
            if rel.as_posix().startswith(("etc/init.d/", "usr/bin/", "usr/share/udhcpc/")):
                self.assertTrue(os.access(self.t / rel, os.X_OK), rel)

    def test_a_changed_openipc_script_stops_the_build(self):
        for rel in ("usr/share/udhcpc/default.script", "etc/init.d/S95waybeam", "init"):
            was = (self.t / rel).read_text()
            changed = was.replace("ntpd -q -N -n", "ntpd -q -N -n || echo no time").replace('> "$LOG_PATH"', '>"$OTHER"')
            changed = changed.replace("flash_aliased", "flash_is_aliased")
            (self.t / rel).write_text(changed)
            self.assertNotEqual(self.build().returncode, 0, rel)
            (self.t / rel).write_text(was)


if __name__ == "__main__":
    unittest.main()
