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
import sys
import tempfile
import threading
import time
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
		persistent-keepalive) echo "$2" >>"$S/keepalive"; shift 2 ;;
		private-key | allowed-ips) shift 2 ;;
		peer) echo "$2" >"$S/peer"; shift 2 ;;
		endpoint) echo "$2" >"$S/endpoint"; shift 2 ;;
		*) shift ;;
		esac
	done ;;
show)
	ep=$(cat "$S/endpoint" 2>/dev/null)
	case "$3" in
	latest-handshakes)
		# like the kernel: the time of the last handshake stays after the hub is gone
		if [ -n "$ep" ] && [ "$ep" = "$(cat "$UHWG_ROOT/hub_at" 2>/dev/null)" ]; then date +%s >"$S/hs"; fi
		echo "$(cat "$S/peer") $(cat "$S/hs" 2>/dev/null || echo 0)" ;;
	endpoints) echo "$(cat "$S/peer") $ep" ;;
	transfer) echo "$(cat "$S/peer") $(cat "$UHWG_ROOT/rx" 2>/dev/null || echo 10) 20" ;;
	esac ;;
esac
"""

IP_STUB = r"""#!/bin/sh
case "$*" in
"link add dev wg0 type wireguard") mkdir -p "$UHWG_ROOT/sys/class/net/wg0" ;;
"link del dev wg0") rmdir "$UHWG_ROOT/sys/class/net/wg0" 2>/dev/null || exit 1 ;;
"-4 route show dev eth0") cat "$UHWG_ROOT/route" 2>/dev/null ;;
"-4 route get "*) cat "$UHWG_ROOT/routeto_$4" 2>/dev/null ;;
"-6 -o address show scope global") cat "$UHWG_ROOT/v6addr" 2>/dev/null ;;
"-o address show scope global") cat "$UHWG_ROOT/addrs" 2>/dev/null ;;
"route show default") cat "$UHWG_ROOT/defroute" 2>/dev/null ;;
esac
exit 0
"""


# the gateway answers ARP only when the test says so (a host on the camera's own network: when its file is there);
# a new DHCP client only notes how it was started
ARPING_STUB = '#!/bin/sh\nfor a; do :; done\n[ -e "$UHWG_ROOT/arp_$a" ] || [ -e "$UHWG_ROOT/gw_answers" ]\n'
UDHCPC_STUB = '#!/bin/sh\necho "$*" >>"$UHWG_ROOT/udhcpc.started"\n'

# eth0's running DHCP client: notes the signals it gets (USR2 = give the lease back, USR1 = ask for one)
FAKE_UDHCPC = """
import signal, sys, time
log = sys.argv[1]
def note(name):
    def h(*_):
        with open(log, "a") as f:
            f.write(name + "\\n")
    return h
signal.signal(signal.SIGUSR1, note("USR1"))
signal.signal(signal.SIGUSR2, note("USR2"))
open(log, "a").close()
while True:
    time.sleep(0.1)
"""


class Meet:
    """The rendezvous (tools/meet_worker/worker.js in the station's repository): id -> record, first token wins."""

    def __init__(self):
        self.records, self.tokens, self.puts, self.gets = {}, {}, [], []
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
                meet.gets.append(key)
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
        stubs = (("wg", WG_STUB), ("ip", IP_STUB), ("logger", "#!/bin/sh\n"), ("modprobe", "#!/bin/sh\n"),
                 ("arping", ARPING_STUB), ("udhcpc", UDHCPC_STUB))
        for name, text in stubs:
            path = self.bin / name
            path.write_text(text, newline="\n")
            path.chmod(0o755)
        (self.root / "etc/uhyliant/wg.key").write_text("private\n")
        self.meet = Meet()
        self.addCleanup(self.meet.close)
        self.addCleanup(shutil.rmtree, self.root, True)

    def run_uhwg(self, *args, stdin="", clock=None, env_extra=None):
        env = dict(os.environ, UHWG_ROOT=str(self.root), PATH=f"{self.bin}{os.pathsep}{os.environ['PATH']}")
        env.update(env_extra or {})
        if clock is not None:
            (self.root / "clock").write_text(f"{clock}\n")
            env["UHWG_CLOCK"] = str(self.root / "clock")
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

    def test_the_hub_next_to_the_camera_first(self):
        """Owner's drone, 2026-12-10: the camera and the PC on one LAN, the tunnel went through the router's public
        address (hairpin NAT). The PC's LAN address answering on the camera's own network is tried first."""
        lan = "192.168.50.20:51847"
        cfg = self.config(meet=False).replace("endpoint=192.0.2.1:51847\n", f"endpoint=192.0.2.1:51847\nendpoint={lan}\n")
        self.run_uhwg("set", stdin=cfg)
        self.put("routeto_192.0.2.1", "192.0.2.1 via 192.168.50.1 dev eth0  src 192.168.50.10")
        self.put("routeto_192.168.50.20", "192.168.50.20 dev eth0  src 192.168.50.10")
        # on the camera's network but nobody answers there (another LAN with the same numbers): the order kept
        self.run_uhwg("up")
        self.assertEqual(self.state("endpoint"), "192.0.2.1:51847")
        self.put("arp_192.168.50.20", "")
        self.run_uhwg("up")
        self.assertEqual(self.state("endpoint"), lan)
        # the rotation still reaches every address
        seen = set()
        for i in range(4):  # address number i tried long enough: the next one
            (self.root / "var/run/uhwg.index").write_text(f"{i} -1000\n")
            self.run_uhwg("watch-turn", clock=0)
            seen.add(self.state("endpoint"))
        self.assertEqual(seen, {lan, "192.0.2.1:51847"})
        # the tunnel itself or a gateway between is never «next to the camera»
        for route in ("192.168.50.20 dev wg0  src 10.47.1.0", "192.168.50.20 via 192.168.50.1 dev eth0  src 192.168.50.10"):
            self.put("routeto_192.168.50.20", route)
            self.run_uhwg("up")
            self.assertEqual(self.state("endpoint"), "192.0.2.1:51847", route)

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

    # --- both address families (2026-12-11: drone on Starlink, PC on a phone hotspot with IPv4 only) ---------------
    def curl_families(self):
        """curl that notes the family flag it got; with the file no_v4 there is no IPv4 (curl -4 fails)."""
        real = shutil.which("curl").replace("\\", "/")
        path = self.bin / "curl"
        path.write_text(
            '#!/bin/sh\necho "$1" >>"$UHWG_ROOT/curl.log"\n'
            '[ "$1" = -4 ] && [ -e "$UHWG_ROOT/no_v4" ] && exit 7\n'
            '[ "$1" = -6 ] && shift\n'  # the test rendezvous listens on 127.0.0.1: «over IPv6» goes there all the same
            f'exec "{real}" "$@"\n',
            newline="\n",
        )
        path.chmod(0o755)

    def families(self):
        path = self.root / "curl.log"
        out = path.read_text().split() if path.exists() else []
        path.unlink(missing_ok=True)
        return out

    def test_record_goes_over_ipv4_first_and_over_ipv6_only_without_ipv4(self):
        # The rendezvous keeps the address a record came from: sent over IPv4 it has the camera's public IPv4, and
        # the IPv6 addresses are in the record itself.
        self.curl_families()
        self.put("v6addr", "2: eth0    inet6 2001:db8:5::20/64 scope global dynamic \\       valid_lft 86000sec")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up")
        self.run_uhwg("meet-tick", "0")
        self.assertEqual(self.meet.records[CAMERA_ID]["v6"], ["2001:db8:5::20"])
        self.assertEqual([f for f in self.families() if f in ("-4", "-6")][-1:], ["-4"], "PUT over IPv4")
        (self.root / "no_v4").write_text("")
        (self.root / "var/run/uhwg.meetstate").unlink()
        self.meet.records.pop(CAMERA_ID)
        self.run_uhwg("meet-tick", "0")
        self.assertIn(CAMERA_ID, self.meet.records, "no IPv4: sent over IPv6")
        self.assertEqual(self.families()[-2:], ["-4", "-6"])

    def test_hub_ipv6_first_when_the_camera_has_ipv6(self):
        self.meet.records[HUB_ID] = {"v": 1, "port": 51847, "v6": ["2001:db8::7"], "lan": ["192.168.8.20"]}
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up")
        self.put("v6addr", "2: eth0    inet6 2001:db8:5::20/64 scope global dynamic")
        self.run_uhwg("meet-tick", "1")
        found = (self.root / "var/run/uhwg.meet").read_text().split()
        self.assertEqual(found, ["[2001:db8::7]:51847", "203.0.113.5:51847", "192.168.8.20:51847"])
        self.assertEqual(self.state("endpoint"), "[2001:db8::7]:51847")

    def test_lost_link_publishes_at_once_then_every_10_s(self):
        # The drone's dish restarted: the camera's public address is new. Sent at the loss, not ≤60 s later.
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 3)
        self.assertEqual(self.meet.puts.count(CAMERA_ID), 1, "published once while the link lived (t=100)")
        self.put("hub_at", "")  # gone, and not in the rendezvous
        self.run_uhwg("watch-turn", clock=103)
        self.assertEqual(self.meet.puts.count(CAMERA_ID), 1, "not lost yet")
        self.run_uhwg("watch-turn", clock=104)
        self.assertEqual(self.meet.puts.count(CAMERA_ID), 2, "lost at 104: published at once")
        for t in range(105, 125):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.meet.puts.count(CAMERA_ID), 4, "then at 114 and 124")

    # --- how fast (owner 2026-12-11: «максимально швидке з’єднання після зміни IP на іншого провайдера чи Starlink»)
    def back_after(self, start, limit=10):
        """Turns from `start` until the camera points at the hub's new place (a packet goes there in that turn): the
        seconds it took."""
        for t in range(start, start + limit):
            self.run_uhwg("watch-turn", clock=t)
            if self.state("endpoint") == (self.root / "hub_at").read_text().strip():
                return t - start
        self.fail("not found")

    def test_hub_pc_on_another_provider_back_within_5_s(self):
        # The PC (hub) moved to another provider at t=103: its heartbeat stops, it publishes its new place at once.
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config(extra="endpoint=198.51.100.9:51847\n"))
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 3)
        self.meet.records[HUB_ID] = {"v": 1, "port": 51847, "v6": ["2001:db8::7"]}
        self.put("hub_at", "203.0.113.5:51847")  # the new provider's IPv4 (the camera has no IPv6)
        took = self.back_after(103)
        print(f"\n  hub PC on another provider (IPv4): the camera points at it {took} s after the change")
        self.assertLessEqual(took, 3)

    def test_both_on_ipv6_the_hubs_ipv6_first_back_within_5_s(self):
        self.put("v6addr", "2: eth0    inet6 2001:db8:5::20/64 scope global dynamic")
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 3)
        self.meet.records[HUB_ID] = {"v": 1, "port": 51847, "v6": ["2001:db8::7"], "lan": ["192.168.8.20"]}
        self.put("hub_at", "[2001:db8::7]:51847")
        took = self.back_after(103)
        print(f"\n  hub PC on another Starlink (IPv6 both sides): {took} s")
        self.assertLessEqual(took, 3)

    def test_the_hubs_ipv6_unreachable_its_ipv4_next_second(self):
        # IPv6 first, but the hub's router drops incoming IPv6: its IPv4 gets the next second
        self.put("v6addr", "2: eth0    inet6 2001:db8:5::20/64 scope global dynamic")
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 3)
        self.meet.records[HUB_ID] = {"v": 1, "port": 51847, "v6": ["2001:db8::7"]}
        self.put("hub_at", "203.0.113.5:51847")
        took = self.back_after(103)
        print(f"\n  hub's IPv6 closed, IPv4 next: {took} s")
        self.assertLessEqual(took, 4)

    def test_cameras_own_new_address_is_published_and_the_hub_poked_in_the_same_second(self):
        # The drone's network changed (another Starlink, a new IPv6 prefix, another gateway): no DHCP hook for IPv6
        self.put("addrs", "2: eth0    inet 192.168.1.20/24 brd 192.168.1.255 scope global eth0\n"
                          "2: eth0    inet6 2001:db8:5::20/64 scope global dynamic mngtmpaddr \\       valid_lft 86000sec")
        self.put("defroute", "default via 192.168.1.1 dev eth0")
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 6)
        puts = self.meet.puts.count(CAMERA_ID)
        pokes = self.state("keepalive").split().count("0")
        # only the lifetime changed: not a new network
        self.put("addrs", "2: eth0    inet 192.168.1.20/24 brd 192.168.1.255 scope global eth0\n"
                          "2: eth0    inet6 2001:db8:5::20/64 scope global dynamic mngtmpaddr \\       valid_lft 85990sec")
        self.put("rx", "2000")
        self.run_uhwg("watch-turn", clock=106)
        self.assertEqual(self.meet.puts.count(CAMERA_ID), puts)
        self.put("addrs", "2: eth0    inet 192.168.1.20/24 brd 192.168.1.255 scope global eth0\n"
                          "2: eth0    inet6 2001:db8:9::20/64 scope global dynamic mngtmpaddr")
        self.put("rx", "2001")
        self.run_uhwg("watch-turn", clock=107)
        self.assertEqual(self.meet.puts.count(CAMERA_ID), puts + 1, "published in the same second")
        self.assertEqual(self.state("keepalive").split().count("0"), pokes + 1, "and a packet to the hub at once")
        self.put("defroute", "default via 192.168.100.1 dev eth0")
        self.put("rx", "2002")
        self.run_uhwg("watch-turn", clock=108)
        self.assertEqual(self.meet.puts.count(CAMERA_ID), puts + 2, "another gateway: published again")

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


    # --- fast return (owner, 2026-12-08: video back in under 10 s after the hub PC changed network) -----------------
    def put(self, name, text):
        (self.root / name).write_text(text + "\n")

    def heartbeat(self, start, seconds):
        """The station's heartbeat through the tunnel: the bytes received grow every second."""
        for t in range(start, start + seconds):
            self.put("rx", str(1000 + t))
            self.run_uhwg("watch-turn", clock=t)

    def test_hub_moved_is_found_2_seconds_after_its_heartbeat_stopped(self):
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 4)
        self.assertEqual(self.meet.gets, [], "a live link never asks the rendezvous")
        # The PC moved (another provider): its heartbeat stops, its new place is in the rendezvous.
        self.meet.records[HUB_ID] = {"v": 1, "port": 51847}
        self.put("hub_at", "203.0.113.5:51847")
        self.run_uhwg("watch-turn", clock=104)
        self.assertEqual(self.state("endpoint"), "192.0.2.1:51847", "1 s of quiet: not lost yet")
        self.run_uhwg("watch-turn", clock=105)
        self.assertEqual(self.state("endpoint"), "203.0.113.5:51847", "2 s of quiet: the new place at once")
        self.assertEqual(self.meet.gets, [HUB_ID])

    def test_lost_hub_is_asked_for_every_1_s_and_each_address_gets_1_s(self):
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config(extra="endpoint=198.51.100.9:51847\n"))
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 3)
        self.put("hub_at", "203.0.113.5:51847")  # not published yet
        tried = []
        for t in range(103, 112):
            self.run_uhwg("watch-turn", clock=t)
            tried.append(self.state("endpoint"))
        self.assertEqual(self.meet.gets.count(HUB_ID), 8, "every second from 104 to 111")
        self.assertEqual(tried[:4], ["192.0.2.1:51847", "198.51.100.9:51847", "192.0.2.1:51847", "198.51.100.9:51847"],
                         "lost at 104: the next address at once, then each 1 s")
        self.meet.records[HUB_ID] = {"v": 1, "port": 51847}
        self.run_uhwg("watch-turn", clock=113)
        self.assertEqual(self.state("endpoint"), "203.0.113.5:51847")
        self.put("rx", "5000")  # bytes again: found
        self.run_uhwg("watch-turn", clock=114)
        self.assertEqual(self.state("endpoint"), "203.0.113.5:51847")

    def test_both_behind_carrier_nat_the_hubs_relay_is_tried_last_and_kept(self):
        # Drone on Starlink, PC on a phone (2026-12-11): no direct path. The hub opened a Cloudflare TURN relay for
        # this camera (station turn_relay.py) and named it in its record; another camera's relay is not ours.
        other = "f" * 32
        self.meet.records[HUB_ID] = {
            "v": 1, "port": 51847, "lan": ["192.168.8.20"],
            "relay": {other: "141.101.90.7:40001", CAMERA_ID: "141.101.90.7:40002"},
        }  # fmt: skip
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 3)
        self.put("hub_at", "141.101.90.7:40002")  # only the relay answers now
        tried = []
        for t in range(103, 112):
            self.run_uhwg("watch-turn", clock=t)
            tried.append(self.state("endpoint"))
        found = (self.root / "var/run/uhwg.meet").read_text().split()
        self.assertEqual(found[-1], "141.101.90.7:40002", "our relay, last")
        self.assertNotIn("141.101.90.7:40001", found)
        self.assertIn("141.101.90.7:40002", tried)
        while self.state("endpoint") != "141.101.90.7:40002":
            t += 1
            self.run_uhwg("watch-turn", clock=t)
            self.assertLess(t, 130, tried)
        self.put("rx", "9000")  # the hub's heartbeat through the relay: found, kept
        for t in range(t + 1, t + 4):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.state("endpoint"), "141.101.90.7:40002")

    def test_a_relay_that_is_not_a_plain_address_is_ignored(self):
        self.meet.records[HUB_ID] = {"v": 1, "port": 51847, "relay": {CAMERA_ID: "$(reboot):1"}}
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up")
        self.run_uhwg("meet-tick", "1")
        found = (self.root / "var/run/uhwg.meet").read_text().split()
        self.assertTrue(found and all("reboot" not in f for f in found), found)

    def test_an_idle_tunnel_without_heartbeat_is_never_taken_for_a_lost_one(self):
        # An older station sends nothing through the tunnel: only the handshake says the link lives (as before).
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        for t in range(100, 130):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.state("endpoint"), "192.0.2.1:51847")
        self.assertEqual(self.meet.gets, [])


    # --- the cable (owner, 2026-12-08: moved from the home router to Starlink without a power cycle) ---------------
    def cable(self, dhcp=True, carrier=1, client=True):
        """eth0 with OpenIPC's stanza (DHCP or static) and, for DHCP, a running udhcpc."""
        (self.root / "etc/network/interfaces.d").mkdir(parents=True, exist_ok=True)
        (self.root / "etc/network/interfaces").write_text("iface lo inet loopback\n\nsource-dir /etc/network/interfaces.d\n")
        stanza = "iface eth0 inet dhcp\n" if dhcp else "iface eth0 inet static\n    address 192.168.1.50\n"
        (self.root / "etc/network/interfaces.d/eth0").write_text(stanza)
        (self.root / "sys/class/net/eth0").mkdir(parents=True, exist_ok=True)
        self.carrier(carrier)
        self.signals = self.root / "udhcpc.signals"
        if dhcp and client:
            proc = subprocess.Popen([sys.executable, "-c", FAKE_UDHCPC, str(self.signals)])
            self.addCleanup(proc.wait)
            self.addCleanup(proc.kill)
            (self.root / "var/run/udhcpc.eth0.pid").write_text(f"{proc.pid}\n")
            (self.root / f"proc/{proc.pid}").mkdir(parents=True)
            (self.root / f"proc/{proc.pid}/comm").write_text("udhcpc\n")
            for _ in range(50):
                if self.signals.exists():
                    break
                time.sleep(0.1)

    def carrier(self, on):
        (self.root / "sys/class/net/eth0/carrier").write_text(f"{on}\n")

    def got(self, want):
        """The signals the DHCP client got (they arrive a moment after uhwg sent them)."""
        for _ in range(30):
            got = self.signals.read_text().split() if self.signals.exists() else []
            if len(got) >= len(want):
                break
            time.sleep(0.1)
        return got

    def started(self):
        for _ in range(20):
            path = self.root / "udhcpc.started"
            if path.exists():
                return path.read_text().splitlines()
            time.sleep(0.1)
        return []

    def test_cable_moved_to_another_router_new_lease_and_published_at_once(self):
        self.cable()
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.run_uhwg("dhcp", "bound", env_extra={"interface": "eth0", "ip": "192.168.1.50"})
        self.heartbeat(100, 6)
        puts = self.meet.puts.count(CAMERA_ID)
        self.assertGreaterEqual(puts, 1, "published at the start")
        self.assertEqual(self.got([]), [], "a live link: DHCP left alone")
        # The cable out of the home router…
        self.carrier(0)
        for t in range(106, 116):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.got([]), [], "no cable: nothing to ask")
        # … and into the Starlink one: the lease is given back and a new one asked for, the tunnel woken.
        self.carrier(1)
        self.run_uhwg("watch-turn", clock=116)
        self.assertEqual(self.got(["USR2", "USR1"]), ["USR2", "USR1"])
        self.assertEqual(self.state("keepalive").split()[-2:], ["0", "15"], "a keepalive at once")
        # udhcpc got the Starlink address: the camera publishes itself at the next turn (not after PUT_STALE_S).
        before = self.meet.puts.count(CAMERA_ID)
        self.run_uhwg("dhcp", "bound", env_extra={"interface": "eth0", "ip": "192.168.100.23"})
        self.run_uhwg("watch-turn", clock=117)
        self.assertEqual(self.meet.puts.count(CAMERA_ID), before + 1)
        self.assertIn(HUB_ID, self.meet.gets, "and asks where the hub is")
        # The same address renewed later is no news.
        self.run_uhwg("dhcp", "renew", env_extra={"interface": "eth0", "ip": "192.168.100.23"})
        self.assertFalse((self.root / "var/run/uhwg.kick").exists())
        self.run_uhwg("dhcp", "bound", env_extra={"interface": "wlan0", "ip": "10.9.9.9"})
        self.assertFalse((self.root / "var/run/uhwg.kick").exists())

    def test_quick_replug_new_address_is_published_at_the_next_turn(self):
        # The cable out for under 3 s: the tunnel is not taken for lost, yet the address changed.
        self.cable()
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 6)
        before = self.meet.puts.count(CAMERA_ID)
        self.run_uhwg("dhcp", "bound", env_extra={"interface": "eth0", "ip": "192.168.100.23"})
        self.put("rx", "7000")
        self.run_uhwg("watch-turn", clock=106)  # 106 % 5 != 0: not the usual look
        self.assertEqual(self.meet.puts.count(CAMERA_ID), before + 1)

    def test_static_address_is_never_touched(self):
        self.cable(dhcp=False)
        self.put("route", "default via 192.168.1.1 dev eth0")  # a gateway that does not answer
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 3)
        self.put("hub_at", "203.0.113.99:51847")  # the hub silent from here on
        self.carrier(0)
        self.run_uhwg("watch-turn", clock=103)
        self.carrier(1)
        for t in range(104, 300, 3):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.started(), [])
        self.assertFalse(self.signals.exists())

    def test_hub_silent_30_s_with_no_gateway_asks_dhcp_then_every_2_min(self):
        self.cable()
        self.put("route", "192.168.1.0/24 dev eth0 scope link\ndefault via 192.168.1.1 dev eth0")  # the home router's, not there any more
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 3)
        self.put("hub_at", "203.0.113.99:51847")
        for t in range(103, 134):  # lost at 104 (2 s without the heartbeat)
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.got([]), [], "silent under 30 s: not yet")
        self.run_uhwg("watch-turn", clock=134)
        self.assertEqual(self.got(["USR2", "USR1"]), ["USR2", "USR1"])
        for t in range(135, 253, 4):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(len(self.got([])), 2, "not again before 2 min")
        self.run_uhwg("watch-turn", clock=254)
        self.assertEqual(self.got(["USR2", "USR1"] * 2), ["USR2", "USR1"] * 2)

    def test_hub_silent_but_the_gateway_answers_the_network_is_left_alone(self):
        self.cable()
        self.put("route", "default via 192.168.1.1 dev eth0")
        self.put("gw_answers", "")
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 3)
        self.put("hub_at", "203.0.113.99:51847")  # the hub PC is off; the camera's network is fine
        for t in range(103, 400, 5):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.got([]), [])

    def test_no_dhcp_client_left_a_new_one_is_started_in_the_background(self):
        # No server answered at boot: ifup's udhcpc (-n) gave up and left the rescue address.
        self.cable(client=False)
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.carrier(0)
        self.run_uhwg("watch-turn", clock=100)
        self.carrier(1)
        self.run_uhwg("watch-turn", clock=101)
        self.assertEqual(self.started(), [f"-R -b -p {self.root}/var/run/udhcpc.eth0.pid -i eth0"])

    def test_a_live_link_and_cable_are_never_touched(self):
        self.cable()
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        after_up = self.state("keepalive").split()  # set, and a packet to the hub at once (poke)
        self.heartbeat(100, 60)
        self.assertEqual(self.got([]), [])
        self.assertEqual(self.started(), [])
        self.assertEqual(self.state("keepalive").split(), after_up, "a live link: no packets forced")


if __name__ == "__main__":
    unittest.main()
