"""uhlastlog (the last log lines kept on the flash) and S03uhlastboot with stand-in camera commands."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay"

os.environ["UH_LIB"] = str(Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay/usr/share/uhyliant/uh.sh")
STANDINS = {
    "sleep": 'echo "sleep $*" >>"$UHT/calls"\n',
    "sync": 'echo sync >>"$UHT/calls"\n',
    "logread": 'cat "$UHT/log"\n',
    "logger": "exit 0\n",
    "pidof": "exit 0\n",  # «the watchdog is already held»: nothing armed here
    "watchdog": "exit 0\n",
}


@unittest.skipUnless(shutil.which("sh"), "needs sh")
class LastLog(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhll-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        (self.root / "bin").mkdir()
        for name, text in STANDINS.items():
            path = self.root / "bin" / name
            path.write_text("#!/bin/sh\n" + text, newline="\n")
            path.chmod(0o755)
        (self.root / "boot_id").write_text("b00t-1\n")
        (self.root / "log").write_text("Dec  9 15:18:01 kernel: agent started from 192.0.2.10\n")

    def run_it(self, uptime, loops):
        (self.root / "uptime").write_text(f"{uptime} 1.00\n")
        env = dict(
            os.environ,
            UHT=str(self.root),
            PATH=f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}",
            UHLL_FLASH=(self.root / "flash/lastlog.txt").as_posix(),
            UHLL_UPTIME=str(self.root / "uptime"),
            UHLL_BOOT_ID=str(self.root / "boot_id"),
            UHLL_LOOPS=str(loops),
            UHLL_TAPE=str(self.root / "tape"),
        )
        subprocess.run(["sh", str(ROOT / "usr/bin/uhlastlog")], env=env, check=True, timeout=20)
        calls = self.root / "calls"
        out = calls.read_text().splitlines() if calls.exists() else []
        calls.unlink(missing_ok=True)
        return out

    def test_early_boot_is_copied_every_10_s(self):
        """2026-12-09 17:18: the camera hung ~60 s after power-on, before the first once-a-minute copy."""
        calls = self.run_it("25.40", loops=2)
        self.assertEqual(calls[0], "sleep 10", "first copy 10 s after start, not 60")
        copy = (self.root / "flash/lastlog.txt").read_text()
        self.assertTrue(copy.startswith("# boot b00t-1 uptime 25.40 s"), "each copy names its boot")
        self.assertIn("agent started from x.x.x.x", copy, "no addresses on the flash")
        self.assertEqual(calls.count("sync"), 1, "an unchanged log is not written again")

    def test_the_agents_numbers_go_to_the_flash_after_the_log(self):
        """Audit 2026-12-15: a watchdog reset clears the RAM log; the flash keeps the numbers before the hang."""
        tape = "".join(f"up={100 + n * 10} temp=612 load=130 cpu=55 fps=300 sens=30 kbps=3000 quiet=2\n" for n in range(40))
        (self.root / "tape").write_text(tape)
        self.run_it("25.40", loops=1)
        copy = (self.root / "flash/lastlog.txt").read_text()
        head, _, numbers = copy.partition("# tape\n")
        self.assertIn("agent started from x.x.x.x", head)
        lines = numbers.splitlines()
        self.assertEqual(len(lines), 30, "the newest 30")
        self.assertEqual(lines[-1], "up=490 temp=612 load=130 cpu=55 fps=300 sens=30 kbps=3000 quiet=2")
        # numbers that moved on = a new copy even when the log did not change (the same budget: rounds, not lines)
        (self.root / "tape").write_text(tape + "up=500 temp=700 load=130 cpu=55 fps=0 sens=30 kbps=0 quiet=3\n")
        calls = self.run_it("25.40", loops=1)
        self.assertEqual(calls.count("sync"), 1)
        self.assertIn("up=500 temp=700", (self.root / "flash/lastlog.txt").read_text())

    def test_no_key_print_reaches_the_flash(self):
        (self.root / "log").write_text(
            "dropbear: Pubkey auth succeeded for root with ssh-ed25519 key SHA256:AbCdEf from 203.0.113.77:51000\n"
        )
        self.run_it("25.40", loops=1)
        copy = (self.root / "flash/lastlog.txt").read_text()
        self.assertIn("Pubkey auth succeeded", copy)
        self.assertNotIn("AbCdEf", copy)
        self.assertNotIn("203.0.113", copy)

    def test_without_an_agent_there_is_no_tape_line(self):
        self.run_it("25.40", loops=1)
        self.assertNotIn("# tape", (self.root / "flash/lastlog.txt").read_text())

    def test_later_once_a_minute(self):
        self.assertEqual(self.run_it("400.00", loops=1)[0], "sleep 60")

    def test_a_quiet_log_still_leaves_an_alive_pulse_every_5_min(self):
        """2026-12-10: nothing was logged for 12 min before uhguard's reboot; the copy looked like the camera died."""
        sleep = self.root / "bin" / "sleep"  # time moves on while it sleeps
        sleep.write_text(
            '#!/bin/sh\necho "sleep $*" >>"$UHT/calls"\nset -- $(cat "$UHT/uptime")\n'
            'echo "$(( ${1%.*} + 60 )).00 1.00" >"$UHT/uptime"\n',
            newline="\n",
        )
        self.run_it("400.00", loops=6)  # copy at 460, then quiet: 520 … 760
        alive = (self.root / "flash/alive").read_text()
        self.assertEqual(alive.strip(), "boot=b00t-1 uptime=760.00", "one pulse 5 min after the last copy")
        self.assertIn("uptime 460.00 s", (self.root / "flash/lastlog.txt").read_text(), "the log copy itself unchanged")

    def test_boot_collect_forgets_the_old_copy(self):
        text = (ROOT / "etc/init.d/S03uhlastboot").read_text()
        start = text.split("start)", 1)[1]
        self.assertLess(start.index('>"$KEEP.1"'), start.index('rm -f "$FLASH"'), "kept in lastboot.1 first")
        self.assertLess(start.index('rm -f "$FLASH"'), start.index("uhlastlog"), "removed before the new copier")


if __name__ == "__main__":
    unittest.main()
