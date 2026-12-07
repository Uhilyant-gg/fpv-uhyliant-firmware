"""uhwg (the camera's WireGuard link) with stand-ins for `wg` and `ip` and a local rendezvous like uh-meet.

Runs the real script with sh; the «hub» answers a handshake only when the camera points at the hub's current address
(a file the test writes), so a hub that changed network is found only through the rendezvous.
"""

from __future__ import annotations

import hashlib
import http.server
import json
import os
import shutil
import subprocess
import tempfile
import threading
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
UHWG = HERE.parent / "uhyliant/package/uhyliant-base/overlay/usr/bin/uhwg"
CAMERA_PUB = "C" * 43 + "="
HUB_KEY = "H" * 43 + "="
HUB_ID = hashlib.sha256(HUB_KEY.encode()).hexdigest()[:32]
CAMERA_ID = hashlib.sha256(CAMERA_PUB.encode()).hexdigest()[:32]

WG_STUB = r"""#!/bin/sh
S=$UHWG_ROOT/wgstate
mkdir -p "$S"
case "$1" in
pubkey) cat >/dev/null; echo "CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC=" ;;
set)
	shift 2
	while [ $# -gt 0 ]; do
		case "$1" in
		listen-port) echo "$2" >"$S/listen"; shift 2 ;;
		private-key | allowed-ips | persistent-keepalive) shift 2 ;;
		peer) echo "$2" >"$S/peer"; shift 2 ;;
		endpoint) echo "$2" >"$S/endpoint"; shift 2 ;;
		*) shift ;;
		esac
	done ;;
show)
	ep=$(cat "$S/endpoint" 2>/dev/null)
	case "$3" in
	latest-handshakes)
		if [ -n "$ep" ] && [ "$ep" = "$(cat "$UHWG_ROOT/hub_at" 2>/dev/null)" ]; then t=$(date +%s); else t=0; fi
		echo "$(cat "$S/peer") $t" ;;
	endpoints) echo "$(cat "$S/peer") $ep" ;;
	transfer) echo "$(cat "$S/peer") 10 20" ;;
	esac ;;
esac
"""

IP_STUB = r"""#!/bin/sh
case "$*" in
"link add dev wg0 type wireguard") mkdir -p "$UHWG_ROOT/sys/class/net/wg0" ;;
"link del dev wg0") rmdir "$UHWG_ROOT/sys/class/net/wg0" 2>/dev/null || exit 1 ;;
esac
exit 0
"""


class Meet:
    """The rendezvous (tools/meet_worker/worker.js in the station's repository): id -> record, first token wins."""

    def __init__(self):
        self.records, self.tokens, self.puts = {}, {}, []
        self.public = {CAMERA_ID: "198.51.100.20", HUB_ID: "203.0.113.5"}
        meet = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def _send(self, code, body):
                data = json.dumps(body).encode()
                self.send_response(code)
                self.send_header("content-type", "application/json")
                self.send_header("content-length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_GET(self):
                key = self.path.rsplit("/", 1)[-1]
                if key not in meet.records:
                    return self._send(404, {"error": "unknown"})
                return self._send(200, {"rec": meet.records[key], "ip": meet.public.get(key, ""), "at": 1, "you": ""})

            def do_PUT(self):
                key = self.path.rsplit("/", 1)[-1]
                token = (self.headers.get("authorization") or "").removeprefix("Bearer ").strip()
                body = self.rfile.read(int(self.headers.get("content-length") or 0))
                if len(token) < 20:
                    return self._send(401, {"error": "token"})
                if meet.tokens.setdefault(key, token) != token:
                    return self._send(403, {"error": "taken"})
                meet.records[key] = json.loads(body)
                meet.puts.append(key)
                return self._send(200, {"ok": True})

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self.server.server_address[1]}"
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def close(self):
        self.server.shutdown()


@unittest.skipUnless(shutil.which("sh") and shutil.which("curl") and Path("/proc/uptime").exists(), "needs sh + curl")
class UhwgTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhwg-"))
        self.bin = self.root / "bin"
        for d in ("etc/uhyliant", "var/run", "sys/class/net", "bin"):
            (self.root / d).mkdir(parents=True, exist_ok=True)
        for name, text in (("wg", WG_STUB), ("ip", IP_STUB), ("logger", "#!/bin/sh\n"), ("modprobe", "#!/bin/sh\n")):
            path = self.bin / name
            path.write_text(text, newline="\n")
            path.chmod(0o755)
        (self.root / "etc/uhyliant/wg.key").write_text("private\n")
        self.meet = Meet()
        self.addCleanup(self.meet.close)
        self.addCleanup(shutil.rmtree, self.root, True)

    def run_uhwg(self, *args, stdin=""):
        env = dict(os.environ, UHWG_ROOT=str(self.root), PATH=f"{self.bin}{os.pathsep}{os.environ['PATH']}")
        return subprocess.run([*os.environ.get("UHWG_SH", "sh").split(), str(UHWG), *args], input=stdin, capture_output=True, text=True, env=env, timeout=60)

    def config(self, meet=True, extra=""):
        lines = ["address=10.47.1.0/16", "allowed=10.47.0.0/16", f"hub_key={HUB_KEY}", "endpoint=192.0.2.1:51847"]
        lines += ["keepalive=15", "listen=51848"]
        if meet:
            lines += [f"meet={self.meet.url}", f"meet_hub={HUB_ID}"]
        return "\n".join(lines) + "\n" + extra

    def state(self, name):
        try:
            return (self.root / "wgstate" / name).read_text().strip()
        except OSError:
            return ""

    def test_check_takes_the_new_keys_and_refuses_half_of_them(self):
        self.assertEqual(self.run_uhwg("set", stdin=self.config()).returncode, 0)
        self.assertEqual(self.run_uhwg("set", stdin=self.config(meet=False)).returncode, 0)
        half = self.config(meet=False) + f"meet_hub={HUB_ID}\n"
        self.assertEqual(self.run_uhwg("set", stdin=half).returncode, 2)
        for bad in ("meet=ftp://x\n", "meet=https://a b\n", f"meet=https://x\nmeet_hub={HUB_ID[:-1]}\n", "listen=x\n"):
            self.assertEqual(self.run_uhwg("set", stdin=self.config(meet=False) + bad).returncode, 2, bad)

    def test_fixed_port_and_the_first_address(self):
        self.run_uhwg("set", stdin=self.config())
        self.assertEqual(self.run_uhwg("up").returncode, 0)
        self.assertEqual(self.state("listen"), "51848")
        self.assertEqual(self.state("endpoint"), "192.0.2.1:51847")

    def test_hub_moved_is_found_through_the_rendezvous(self):
        # The hub PC went from home to Starlink: wg.conf knows only the old address.
        self.meet.records[HUB_ID] = {"v": 1, "port": 51847, "v6": ["2001:db8::7"], "lan": ["192.168.8.20"]}
        (self.root / "hub_at").write_text("203.0.113.5:51847\n")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up")
        self.assertIn("handshake=-1", self.run_uhwg("status").stdout)
        done = self.run_uhwg("meet-tick", "1")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(self.state("endpoint"), "203.0.113.5:51847")
        status = self.run_uhwg("status").stdout
        self.assertIn("handshake=0", status)
        self.assertIn("meet=on", status)
        found = (self.root / "var/run/uhwg.meet").read_text().split()
        self.assertEqual(found, ["203.0.113.5:51847", "[2001:db8::7]:51847", "192.168.8.20:51847"])
        # The camera published where it is: its own port, under sha256 of its public key, with its own token.
        self.assertEqual(self.meet.records[CAMERA_ID]["port"], 51848)
        token = (self.root / "etc/uhyliant/meet.token").read_text().strip()
        self.assertRegex(token, r"^[0-9a-f]{48}$")
        # Sent again only when it changed or after a while (not at every turn).
        self.run_uhwg("meet-tick", "0")
        self.assertEqual(self.meet.puts.count(CAMERA_ID), 1)

    def test_a_hostile_record_gives_no_strange_address(self):
        self.meet.records[HUB_ID] = {"v": 1, "port": 51847, "lan": ["1.2.3.4;reboot", "$(reboot)", "10.0.0.1"]}
        self.meet.public[HUB_ID] = "x'y"
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up")
        self.run_uhwg("meet-tick", "1")
        self.assertEqual((self.root / "var/run/uhwg.meet").read_text().split(), ["10.0.0.1:51847"])

    def test_without_meet_nothing_is_asked(self):
        self.run_uhwg("set", stdin=self.config(meet=False))
        self.run_uhwg("up")
        self.run_uhwg("meet-tick", "1")
        self.assertEqual(self.meet.puts, [])
        self.assertFalse((self.root / "etc/uhyliant/meet.token").exists())
        self.assertIn("meet=off", self.run_uhwg("status").stdout)

    def test_another_cameras_token_is_refused(self):
        self.meet.tokens[CAMERA_ID] = "someone-else-0123456789abcdef"
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up")
        self.run_uhwg("meet-tick", "1")
        self.assertNotIn(CAMERA_ID, self.meet.records)


if __name__ == "__main__":
    unittest.main()
