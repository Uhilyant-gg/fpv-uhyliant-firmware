"""uhssh: SSH listens only on the station's own networks (audit 2026-12-15, №5): the cable's private IPv4, the group's
WireGuard tunnel and 127.0.0.1; never Wi-Fi, a public address or IPv6. A new address restarts only the listener."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

OVERLAY = Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay"
UHSSH = OVERLAY / "usr/bin/uhssh"
SH = os.environ.get("UHWG_SH", "sh").split()

# busybox/iproute2 `ip -o -4 addr show`
ADDRS = """1: lo    inet 127.0.0.1/8 scope host lo\\       valid_lft forever preferred_lft forever
2: eth0    inet 192.168.1.50/24 brd 192.168.1.255 scope global eth0\\       valid_lft forever preferred_lft forever
2: eth0    inet 169.254.7.9/16 scope link eth0\\       valid_lft forever preferred_lft forever
3: wlan0    inet 192.168.43.20/24 brd 192.168.43.255 scope global wlan0\\       valid_lft forever preferred_lft forever
5: wg0    inet 10.77.0.5/24 scope global wg0\\       valid_lft forever preferred_lft forever
"""


@unittest.skipUnless(shutil.which("sh"), "needs sh")
class UhsshTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhssh-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        (self.root / "bin").mkdir()
        self.addrs = self.root / "addrs"
        self.addrs.write_text(ADDRS)
        for name, text in {
            "ip": 'cat "$UHT/addrs"\n',
            "logger": 'echo "logger $*" >>"$UHT/calls"\n',
            "restart": 'echo restart >>"$UHT/calls"\n',
        }.items():
            path = self.root / "bin" / name
            path.write_text("#!/bin/sh\n" + text, newline="\n")
            path.chmod(0o755)

    def env(self, **extra):
        return dict(
            os.environ,
            UHT=str(self.root),
            PATH=f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}",
            UHSSH_EVERYWHERE=str(self.root / "ssh_everywhere"),
            UHSSH_RESTART=str(self.root / "bin" / "restart"),
            UHSSH_EVERY="1",
            **extra,
        )

    def args(self) -> str:
        out = subprocess.run([*SH, str(UHSSH), "args"], env=self.env(), capture_output=True, text=True, check=True)
        return out.stdout.strip()

    def test_only_the_cable_lan_and_the_tunnel(self):
        self.assertEqual(self.args(), "-p 127.0.0.1:22 -p 192.168.1.50:22 -p 169.254.7.9:22 -p 10.77.0.5:22")

    def test_never_wifi_a_public_address_or_another_interface(self):
        self.addrs.write_text(
            "2: eth0    inet 203.0.113.7/24 scope global eth0\n"  # a public address on the cable
            "3: wlan0    inet 10.1.1.2/24 scope global wlan0\n"  # Wi-Fi, even private
            "4: usb0    inet 192.168.8.100/24 scope global usb0\n"  # a USB modem
            "2: eth0    inet 100.72.3.4/10 scope global eth0\n"  # CGNAT range on the cable: a LAN
            "2: eth0    inet 172.32.0.1/16 scope global eth0\n"  # just outside 172.16/12: public
        )
        self.assertEqual(self.args(), "-p 127.0.0.1:22 -p 100.72.3.4:22")

    def test_no_address_yet_is_the_loopback_only(self):
        self.addrs.write_text("")
        self.assertEqual(self.args(), "-p 127.0.0.1:22")

    def test_at_most_ten_listeners(self):
        self.addrs.write_text("".join(f"2: eth0    inet 10.0.0.{i}/24 scope global eth0\n" for i in range(1, 20)))
        self.assertEqual(self.args().count("-p "), 10)

    def test_the_escape_hatch_listens_everywhere(self):
        (self.root / "ssh_everywhere").write_text("")
        self.assertEqual(self.args(), "-p 22")

    def test_a_new_address_restarts_the_listener_once(self):
        watch = subprocess.Popen([*SH, str(UHSSH), "watch"], env=self.env())
        try:
            time.sleep(2.5)
            self.assertFalse((self.root / "calls").exists(), "nothing changed: nothing restarted")
            self.addrs.write_text(ADDRS + "5: wg0    inet 10.77.0.6/24 scope global wg0\n")
            time.sleep(3)
            calls = (self.root / "calls").read_text()
            self.assertEqual(calls.count("restart"), 1, calls)
            self.assertNotIn("10.77", calls, "no addresses in the log")
        finally:
            watch.kill()
            watch.wait()


if __name__ == "__main__":
    unittest.main()
