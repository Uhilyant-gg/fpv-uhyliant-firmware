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
os.environ["UH_LIB"] = str(Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay/usr/share/uhyliant/uh.sh")
CAMERA_PUB = "C" * 43 + "="
HUB_KEY = "H" * 43 + "="
HUB_ID = hashlib.sha256(HUB_KEY.encode()).hexdigest()[:32]
CAMERA_ID = hashlib.sha256(CAMERA_PUB.encode()).hexdigest()[:32]
ST1, ST2, ST3 = ("1" * 43 + "=", "2" * 43 + "=", "3" * 43 + "=")  # three stations of the camera's group
ST1_ID, ST3_ID = "a1" * 16, "a3" * 16

WG_STUB = r"""#!/bin/sh
# kernel WireGuard with many peers: wgstate/peers has «<key> <allowed> <endpoint|-> <removed 0|1>»; the hub's (the
# key in wg.conf) endpoint and keepalives are also in wgstate/endpoint and wgstate/keepalive, as before
S=$UHWG_ROOT/wgstate
mkdir -p "$S"
touch "$S/peers"
hub=$(sed -n 's/^hub_key=//p' "$UHWG_ROOT/etc/uhyliant/wg.conf" 2>/dev/null)
field() { awk -v k="$1" -v f="$2" '$1 == k { print $f; exit }' "$S/peers"; }
keep() { # $1 key $2 allowed $3 endpoint
	awk -v k="$1" '$1 != k' "$S/peers" >"$S/peers.new"
	echo "$1 ${2:--} ${3:--}" >>"$S/peers.new"
	mv "$S/peers.new" "$S/peers"
}
case "$1" in
pubkey) cat >/dev/null; echo "CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC=" ;;
set)
	shift 2
	p=
	while [ $# -gt 0 ]; do
		case "$1" in
		listen-port) echo "$2" >"$S/listen"; shift 2 ;;
		persistent-keepalive) [ "$p" = "$hub" ] && echo "$2" >>"$S/keepalive"; shift 2 ;;
		private-key) shift 2 ;;
		allowed-ips) keep "$p" "$2" "$(field "$p" 3)"; shift 2 ;;
		peer) p=$2; echo "$2" >"$S/peer"; [ -n "$(field "$p" 1)" ] || keep "$p" - -; shift 2 ;;
		endpoint) keep "$p" "$(field "$p" 2)" "$2"; [ "$p" = "$hub" ] && echo "$2" >"$S/endpoint"; shift 2 ;;
		remove) awk -v k="$p" '$1 != k' "$S/peers" >"$S/peers.new"; mv "$S/peers.new" "$S/peers"; shift ;;
		*) shift ;;
		esac
	done ;;
show)
	ep=$(cat "$S/endpoint" 2>/dev/null)
	case "$3" in
	latest-handshakes)
		# like the kernel: the time of the last handshake stays after the hub is gone
		if [ -n "$ep" ] && [ "$ep" = "$(cat "$UHWG_ROOT/hub_at" 2>/dev/null)" ]; then date +%s >"$S/hs"; fi
		[ -n "$hub" ] && echo "$hub $(cat "$S/hs" 2>/dev/null || echo 0)"
		# a station answers when the camera points at its address (file at_<its endpoint>)
		awk '$1 != "'"$hub"'" { print $1, $3 }' "$S/peers" | while read -r k e; do
			if [ -e "$UHWG_ROOT/at_$e" ]; then echo "$k $(date +%s)"; else echo "$k 0"; fi
		done ;;
	endpoints) [ -n "$hub" ] && echo "$hub $ep"; awk '$1 != "'"$hub"'" { print $1, $3 }' "$S/peers" ;;
	transfer)
		[ -n "$hub" ] && echo "$hub $(cat "$UHWG_ROOT/rx" 2>/dev/null || echo 10) 20"
		awk '$1 != "'"$hub"'" { print $1, 5, 6 }' "$S/peers" ;;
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
"route replace "* | "route del "*) echo "$*" >>"$UHWG_ROOT/routes.log" ;;
"address add "*) echo "$3" >>"$UHWG_ROOT/addresses.log" ;;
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
        self.passes, self.removed, self.removed_asks = {}, {}, []  # /v1/cam/<id>/removed (the camera's cloud pass)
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
                parts = self.path.split("/")
                if len(parts) == 5 and parts[1:3] == ["v1", "cam"] and parts[4] == "removed":
                    token = (self.headers.get("authorization") or "").removeprefix("Bearer ").strip()
                    meet.removed_asks.append((parts[3], token))
                    if meet.passes.get(parts[3]) != token:
                        return self._send(403, {"error": "token"})
                    return self._send(200, {"removed": meet.removed.get(parts[3], [])})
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

    # --- many stations (plan «акаунти і групи», step 4) -------------------------------------------------------------
    def peers_now(self):
        """wg's peers other than the hub: {key: (allowed, endpoint)}."""
        try:
            lines = (self.root / "wgstate/peers").read_text().split("\n")
        except OSError:
            return {}
        out = {}
        for line in lines:
            f = line.split()
            if len(f) == 3 and f[0] != HUB_KEY:
                out[f[0]] = (f[1], f[2])
        return out

    def kept(self):
        path = self.root / "etc/uhyliant/wg.peers"
        return path.read_text().split("\n") if path.exists() else []

    def note(self, armed, at):
        (self.root / "tmp").mkdir(exist_ok=True)
        (self.root / "tmp/uh_station").write_text(f"at={at}\narmed={armed}\nstation=10.0.0.9\n")

    def test_stations_added_removed_and_set_at_once_and_kept(self):
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        done = self.run_uhwg("peer", "add", ST1, "10.48.0.2/32", ST1_ID, "198.51.100.7:51850", clock=100)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(self.peers_now(), {ST1: ("10.48.0.2/32", "198.51.100.7:51850")})
        self.assertIn("route replace 10.48.0.2/32 dev wg0", (self.root / "routes.log").read_text())
        self.assertEqual(self.kept()[0], f"{ST1} 10.48.0.2/32 {ST1_ID} 198.51.100.7:51850")
        listed = self.run_uhwg("peer", "list").stdout
        self.assertIn(f"peer={ST1} allowed=10.48.0.2/32 meet={ST1_ID} endpoint=198.51.100.7:51850 handshake=-1", listed)
        # the whole list at once: ST1 gone, ST2 and ST3 in
        whole = f"peer={ST2} 10.48.0.3/32 - -\npeer={ST3} 10.48.0.4/32 {ST3_ID} -\n"
        self.assertEqual(self.run_uhwg("peer", "set", stdin=whole, clock=100).returncode, 0)
        self.assertEqual(set(self.peers_now()), {ST2, ST3})
        self.assertIn("route del 10.48.0.2/32 dev wg0", (self.root / "routes.log").read_text())
        self.assertEqual(self.run_uhwg("peer", "del", ST2, clock=100).returncode, 0)
        self.assertEqual(set(self.peers_now()), {ST3})
        # the hub untouched all along
        self.assertEqual(self.state("endpoint"), "192.0.2.1:51847")
        # kept: after a restart (or a reboot) the link comes up with them
        self.run_uhwg("down")
        (self.root / "wgstate/peers").unlink()
        self.run_uhwg("up", clock=100)
        self.assertEqual(self.peers_now(), {ST3: ("10.48.0.4/32", "-")})
        self.assertIn("peers=1", self.run_uhwg("status").stdout)
        # down: changes only kept, applied at the next up
        self.run_uhwg("down")
        self.run_uhwg("peer", "add", ST1, "10.48.0.2/32", clock=100)
        self.assertEqual(len([x for x in self.kept() if x]), 2)

    def test_bad_stations_refused(self):
        self.run_uhwg("set", stdin=self.config())
        for args in (
            ("x", "10.48.0.2/32"),
            (ST1, "10.48.0.0/16"),  # a station is one address, never a network
            (ST1, "10.48.0.2/32", "nothex"),
            (ST1, "10.48.0.2/32", "-", "a name:1"),
            (HUB_KEY, "10.48.0.2/32"),  # the hub is wg.conf's
        ):
            self.assertEqual(self.run_uhwg("peer", "add", *args).returncode, 2, args)
        for whole in (
            f"peer={ST1} 10.48.0.2/32 - - extra\n",
            f"peer={ST1} 10.48.0.2/32 - -\npeer={ST1} 10.48.0.3/32 - -\n",
            "".join(f"peer={chr(65 + i // 26)}{chr(65 + i % 26)}{'A' * 41}= 10.48.0.{i}/32 - -\n" for i in range(33)),
        ):
            self.assertEqual(self.run_uhwg("peer", "set", stdin=whole).returncode, 2, whole[:60])
        self.assertEqual(self.kept(), [])

    def test_no_change_while_armed(self):
        """FLIGHT SAFETY (the plan's main rule): no station, pass or password change acts on an armed drone."""
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.run_uhwg("peer", "add", ST1, "10.48.0.2/32", clock=100)
        self.note(1, 95)
        for done in (
            self.run_uhwg("peer", "add", ST2, "10.48.0.3/32", clock=100),
            self.run_uhwg("peer", "del", ST1, clock=100),
            self.run_uhwg("peer", "set", stdin="", clock=100),
            self.run_uhwg("token", "set", stdin="p" * 40, clock=100),
        ):
            self.assertEqual(done.returncode, 3, done.stderr)
            self.assertIn("armed", done.stderr)
        self.assertEqual(set(self.peers_now()), {ST1})
        self.assertEqual(self.run_uhwg("token", "hash").stdout.strip(), "none")
        # landed (the station notes it at once) / unknown (no flight controller: the station decides) / an old note
        for armed, at in ((0, 99), ("u", 99), (1, 30)):
            self.note(armed, at)
            self.assertEqual(self.run_uhwg("peer", "add", ST2, "10.48.0.3/32", clock=100).returncode, 0, (armed, at))

    def test_any_stations_fresh_armed_note_refuses_set_and_restart_too(self):
        """Audit 2.1.48 F4, F9: a second station rewrote the tunnel of a camera another one flew."""
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        before = (self.root / "etc/uhyliant/wg.conf").read_text()
        other = self.config().replace("192.0.2.1", "192.0.2.99")
        self.note("u", 99)  # the second station knows nothing, and wrote last
        (self.root / "tmp/uh_station.0a1b2c3d").write_text("at=70\narmed=1\nstation=10.0.0.8\n")
        (self.root / "wgstate/hs").write_text("5")
        for args, stdin in ((("set",), other), (("restart",), ""), (("token", "clear"), ""), (("peer", "set"), "")):
            done = self.run_uhwg(*args, stdin=stdin, clock=100)
            self.assertEqual(done.returncode, 3, args)
            self.assertIn("armed", done.stderr)
        self.assertEqual((self.root / "etc/uhyliant/wg.conf").read_text(), before)
        self.assertTrue((self.root / "sys/class/net/wg0").exists())
        (self.root / "tmp/uh_station.0a1b2c3d").write_text("at=99\narmed=0\nstation=10.0.0.8\n")
        self.assertEqual(self.run_uhwg("set", stdin=other, clock=100).returncode, 0)
        self.assertEqual(self.run_uhwg("restart", clock=100).returncode, 0)

    def test_a_name_as_the_hubs_address_is_refused_and_never_looked_up(self):
        """Audit 2.1.48 W14: `wg` asks DNS again and again and holds the boot."""
        named = self.config(meet=False) + "endpoint=hub.example.org:51847\n"
        self.assertEqual(self.run_uhwg("set", stdin=named).returncode, 2)
        # one kept by an older firmware: the link starts with the other addresses
        (self.root / "etc/uhyliant/wg.conf").write_text(
            named.replace("endpoint=192.0.2.1", "endpoint=hub.example.org:51847\nendpoint=192.0.2.1"))
        self.assertEqual(self.run_uhwg("up", clock=100).returncode, 0)
        self.assertEqual(self.state("endpoint"), "192.0.2.1:51847")

    def test_a_full_partition_keeps_the_hub_and_the_stations(self):
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.run_uhwg("peer", "add", ST1, "10.48.0.2/32", clock=100)
        self.run_uhwg("token", "set", stdin="p" * 40, clock=100)
        names = ("wg.conf", "wg.peers", "cloud.token")
        before = [(self.root / "etc/uhyliant" / n).read_text() for n in names]
        for args, stdin in (
            (("set",), self.config().replace("192.0.2.1", "192.0.2.99")),
            (("peer", "add", ST2, "10.48.0.3/32"), ""),
            (("token", "set"), "q" * 40),
        ):
            for n in names:
                (self.root / "etc/uhyliant" / f"{n}.new").unlink(missing_ok=True)
                (self.root / "etc/uhyliant" / f"{n}.new").symlink_to("/dev/full")
            self.assertEqual(self.run_uhwg(*args, stdin=stdin, clock=100).returncode, 4, args)
        self.assertEqual([(self.root / "etc/uhyliant" / n).read_text() for n in names], before)
        self.assertEqual(set(self.peers_now()), {ST1})

    def date_ahead(self, seconds):
        """The camera's wall clock jumps (the station or NTP set it)."""
        path = self.bin / "date"
        path.write_text(f'#!/bin/sh\n[ "$1" = +%s ] && echo $(($({shutil.which("date")} +%s) + {seconds})) || '
                        f'exec {shutil.which("date")} "$@"\n', newline="\n")
        path.chmod(0o755)

    def test_a_clock_jump_with_bytes_growing_is_no_lost_hub(self):
        """Audit 2.1.48 W9: the clock +1 h made the handshake look old and the address moved every 20 s."""
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config(meet=False) + "endpoint=192.0.2.3:51847\n")
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 3)
        self.run_uhwg("status")
        self.put("hub_at", "")  # no new handshake for now: the old one keeps its old time
        self.date_ahead(3600)
        before = self.state("endpoint")
        for t in range(103, 150):
            self.put("rx", str(5000 + t))
            self.run_uhwg("watch-turn", clock=t)
            self.assertEqual(self.state("endpoint"), before, t)

    def test_a_link_that_did_not_come_up_is_tried_again(self):
        """Audit 2.1.48 W10."""
        self.run_uhwg("set", stdin=self.config())
        real = self.bin / "wg.real"
        (self.bin / "wg").rename(real)
        (self.bin / "wg").write_text(f'#!/bin/sh\n[ "$1" = set ] && exit 1\nexec {real} "$@"\n', newline="\n")
        (self.bin / "wg").chmod(0o755)
        self.assertNotEqual(self.run_uhwg("up", clock=100).returncode, 0)
        self.assertFalse((self.root / "sys/class/net/wg0").exists(), "no half-made link left")
        shutil.copy(real, self.bin / "wg")
        self.run_uhwg("watch-turn", clock=110)
        self.assertFalse((self.root / "sys/class/net/wg0").exists(), "not every second")
        self.run_uhwg("watch-turn", clock=131)
        self.assertTrue((self.root / "sys/class/net/wg0").exists())
        self.assertEqual(self.state("endpoint"), "192.0.2.1:51847")
        self.run_uhwg("down")  # taken down on purpose: stays down
        self.run_uhwg("watch-turn", clock=200)
        self.assertFalse((self.root / "sys/class/net/wg0").exists())

    def silent_hub_with_a_note(self, name, armed):
        self.cable()
        self.put("route", "default via 192.168.1.1 dev eth0")  # a dead router
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.heartbeat(100, 3)
        self.put("hub_at", "203.0.113.99:51847")
        (self.root / "tmp").mkdir()
        for t in range(103, 160, 3):
            (self.root / "tmp" / name).write_text(f"at={t}\narmed={armed}\nstation=x\n")
            self.run_uhwg("watch-turn", clock=t)
        return self.got([])

    def test_the_lease_is_not_given_back_while_a_station_says_armed(self):
        """Audit 2.1.48 F10: the hub silent and no gateway, but another station talks to the armed camera by the LAN."""
        self.assertEqual(self.silent_hub_with_a_note("uh_station.0a1b2c3d", 1), [])

    def test_nor_while_it_does_not_know(self):
        self.assertEqual(self.silent_hub_with_a_note("uh_station", "u"), [])

    def test_the_cable_back_while_armed_only_renews_the_lease(self):
        self.cable()
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.note(1, 100)
        self.carrier(0)
        self.run_uhwg("watch-turn", clock=101)
        self.carrier(1)
        self.run_uhwg("watch-turn", clock=102)
        self.assertEqual(self.got(["USR1"]), ["USR1"], "the address stays while the server is asked")

    def test_stations_only_no_hub(self):
        """Step 5 (per-station tunnels): a config with no hub at all; the camera still publishes itself."""
        cfg = f"address=10.49.0.5/16\naddress=10.47.1.0/16\nlisten=51848\nkeepalive=15\nmeet={self.meet.url}\n"
        self.assertEqual(self.run_uhwg("set", stdin=cfg).returncode, 0)
        self.run_uhwg("peer", "add", ST1, "10.48.0.2/32", "-", "198.51.100.7:51850")
        self.assertEqual(self.run_uhwg("up", clock=100).returncode, 0)
        self.assertEqual((self.root / "addresses.log").read_text().split(), ["10.49.0.5/16", "10.47.1.0/16"])
        self.assertEqual(self.peers_now(), {ST1: ("10.48.0.2/32", "198.51.100.7:51850")})
        self.run_uhwg("watch-turn", clock=105)
        self.assertIn(CAMERA_ID, self.meet.records, "published without a hub")
        # half a hub, or the hub's id without a hub: refused
        for extra in (f"hub_key={HUB_KEY}\n", "allowed=10.47.0.0/16\n", f"meet_hub={HUB_ID}\n", "endpoint=192.0.2.1:1\n"):
            self.assertEqual(self.run_uhwg("set", stdin=cfg + extra).returncode, 2, extra)
        self.assertEqual(self.run_uhwg("set", stdin="listen=1\n").returncode, 2, "no address")

    def test_a_station_is_looked_up_while_its_tunnel_is_stale(self):
        self.put("hub_at", "192.0.2.1:51847")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.run_uhwg("peer", "add", ST1, "10.48.0.2/32", ST1_ID, clock=100)
        self.meet.public[ST1_ID] = "203.0.113.77"
        self.meet.records[ST1_ID] = {"v": 1, "port": 51850}
        self.heartbeat(100, 3)
        self.assertEqual(self.peers_now()[ST1][1], "203.0.113.77:51850")
        self.put("at_203.0.113.77:51850", "")  # it answers there: a fresh handshake
        asked = self.meet.gets.count(ST1_ID)
        for t in range(103, 300):
            self.run_uhwg("watch-turn", clock=t)
            self.put("rx", str(100 + t))
        self.assertEqual(self.meet.gets.count(ST1_ID), asked, "a live tunnel: never looked up")

    def test_removed_stations_dropped_by_the_camera_on_the_ground_only(self):
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        self.run_uhwg("peer", "set", stdin=f"peer={ST1} 10.48.0.2/32 - -\npeer={ST2} 10.48.0.3/32 - -\n", clock=100)
        self.assertEqual(self.run_uhwg("token", "set", stdin="p" * 40 + "\n", clock=100).returncode, 0)
        self.assertEqual(self.run_uhwg("token", "hash").stdout.strip(), hashlib.sha256(b"p" * 40).hexdigest())
        self.meet.passes[CAMERA_ID] = "p" * 40
        self.meet.removed[CAMERA_ID] = [ST1, HUB_KEY, "not a key"]
        # no note, armed, unknown: nothing asked, nothing dropped
        for armed in (None, 1, "u"):
            if armed is not None:
                self.note(armed, 100)
            self.run_uhwg("removed-tick", clock=100)
            self.assertEqual(set(self.peers_now()), {ST1, ST2}, armed)
        self.assertEqual(self.meet.removed_asks, [])
        # on the ground: ST1 dropped (wg and kept), ST2 stays, the hub is never the cloud's to take
        self.note(0, 100)
        self.run_uhwg("removed-tick", clock=100)
        self.assertEqual(self.meet.removed_asks, [(CAMERA_ID, "p" * 40)])
        self.assertEqual(set(self.peers_now()), {ST2})
        self.assertEqual([x.split()[0] for x in self.kept() if x], [ST2])
        self.assertEqual(self.state("endpoint"), "192.0.2.1:51847")
        # a wrong pass: refused by the cloud, nothing dropped
        self.meet.removed[CAMERA_ID] = [ST2]
        self.meet.passes[CAMERA_ID] = "q" * 40
        self.run_uhwg("removed-tick", clock=100)
        self.assertEqual(set(self.peers_now()), {ST2})
        # by itself in watch: every REMOVED_S, not at every turn
        self.meet.passes[CAMERA_ID] = "p" * 40
        self.put("hub_at", "192.0.2.1:51847")
        for t in range(101, 160):
            self.note(0, t)
            self.put("rx", str(t))
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(len(self.meet.removed_asks), 2, "not yet: asked at 100")
        self.note(0, 220)
        self.put("rx", "220")
        self.run_uhwg("watch-turn", clock=220)
        self.assertEqual(self.peers_now(), {})

    def test_lost_forgets_stations_and_pass(self):
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("peer", "add", ST1, "10.48.0.2/32")
        self.run_uhwg("token", "set", stdin="p" * 40)
        self.run_uhwg("clear")
        self.assertEqual(self.kept(), [])
        self.assertEqual(self.run_uhwg("token", "hash").stdout.strip(), "none")
        self.assertEqual(self.run_uhwg("token", "set", stdin="short").returncode, 2)


if __name__ == "__main__":
    unittest.main()
