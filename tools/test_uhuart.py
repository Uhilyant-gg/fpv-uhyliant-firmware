"""S00uhuart: every UART but the console at 115200 raw at boot, held open, listed for the station."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay/etc/init.d/S00uhuart"

# stty: records which file its stdin is and its arguments; «bad» in the name = a port that refuses.
STTY = (
    '#!/bin/sh\nme=$(readlink /proc/self/fd/0 2>/dev/null || echo "?")\n'
    'case "$me" in *bad*) exit 1 ;; esac\necho "stty ${me##*/} $*" >>"$UHT/calls"\n'
)


@unittest.skipUnless(shutil.which("sh"), "needs sh")
class UhuartTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhuart-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        for sub in ("bin", "dev"):
            (self.root / sub).mkdir()
        for name, text in (("stty", STTY), ("logger", 'echo "logger $*" >>"$UHT/calls"\n'), ("sleep", "exit 0\n")):
            path = self.root / "bin" / name
            path.write_text(text if text.startswith("#!") else "#!/bin/sh\n" + text, newline="\n")
            path.chmod(0o755)
        (self.root / "cmdline").write_text("console=ttyS0,115200 panic=20 root=/dev/mtdblock3\n")

    def ports(self, *names):
        for name in names:
            (self.root / "dev" / name).write_text("")

    def calls(self):
        path = self.root / "calls"
        return path.read_text().splitlines() if path.exists() else []

    def start(self, cmdline=None):
        if cmdline is not None:
            (self.root / "cmdline").write_text(cmdline)
        env = dict(
            os.environ,
            UHT=str(self.root),
            PATH=f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}",
            UHU_DEVS=(self.root / "dev").as_posix() + "/ttyS*",
            UHU_CMDLINE=str(self.root / "cmdline"),
            UHU_LIST=str(self.root / "list"),
            UHU_ANY="1",
            UHU_FG="1",
        )
        shell = os.environ.get("UHWG_SH", "sh").split()
        done = subprocess.run([*shell, str(SCRIPT), "start"], capture_output=True, text=True, env=env, timeout=30)
        self.assertEqual(done.returncode, 0, done.stderr)
        return (self.root / "list").read_text().splitlines()

    def test_every_uart_but_the_console_is_set_once_and_listed(self):
        self.ports("ttyS0", "ttyS1", "ttyS2", "ttyS3")
        listed = self.start()
        dev = (self.root / "dev").as_posix()
        self.assertEqual(listed, [f"{dev}/ttyS{n} 115200" for n in (1, 2, 3)])
        stty = [c for c in self.calls() if c.startswith("stty")]
        self.assertEqual(len(stty), 3, "each port set exactly once")
        self.assertTrue(all(c.endswith("115200 raw -echo -echoe -echok") for c in stty), stty)
        if all("?" not in c for c in stty):  # /proc/self/fd known here: stty worked on the held descriptor
            self.assertEqual([c.split()[1] for c in stty], ["ttyS1", "ttyS2", "ttyS3"])

    def test_the_console_from_the_command_line_is_left_alone_too(self):
        self.ports("ttyS0", "ttyS1", "ttyS2")
        listed = self.start("console=ttyS2,115200\n")
        self.assertEqual([line.split("/")[-1] for line in listed], ["ttyS1 115200"])

    def test_a_port_that_refuses_is_not_listed(self):
        self.ports("ttyS1", "ttyS2bad")
        listed = self.start()
        self.assertEqual([line.split("/")[-1] for line in listed], ["ttyS1 115200"])
        self.assertTrue(any("cannot set" in c for c in self.calls()))

    def test_no_uart_lists_nothing(self):
        self.ports("ttyS0")
        self.assertEqual(self.start(), [])

    def test_the_list_is_fresh_at_every_boot(self):
        self.ports("ttyS1")
        (self.root / "list").write_text("/dev/ttyS3 57600\n")
        self.assertEqual([line.split("/")[-1] for line in self.start()], ["ttyS1 115200"])


if __name__ == "__main__":
    unittest.main()
