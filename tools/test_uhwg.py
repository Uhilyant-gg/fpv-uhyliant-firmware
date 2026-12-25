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
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
UHWG = HERE.parent / "uhyliant/package/uhyliant-base/overlay/usr/bin/uhwg"
UHKEYS = HERE.parent / "uhyliant/package/uhyliant-base/overlay/usr/bin/uhkeys"
os.environ["UH_LIB"] = str(Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay/usr/share/uhyliant/uh.sh")
CAMERA_PUB = "C" * 43 + "="
HUB_KEY = "H" * 43 + "="
HUB_ID = hashlib.sha256(HUB_KEY.encode()).hexdigest()[:32]
CAMERA_ID = hashlib.sha256(CAMERA_PUB.encode()).hexdigest()[:32]
ST1, ST2, ST3 = ("1" * 43 + "=", "2" * 43 + "=", "3" * 43 + "=")  # three stations of the camera's group
ST1_ID, ST2_ID, ST3_ID = "a1" * 16, "a2" * 16, "a3" * 16
N1, N2, N3 = (hashlib.sha256(k.encode()).hexdigest()[:10] for k in (ST1, ST2, ST3))  # their one name on the camera
HN = hashlib.sha256(HUB_KEY.encode()).hexdigest()[:10]  # the group server's, by its key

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
		endpoint) keep "$p" "$(field "$p" 2)" "$2"; [ "$p" = "$hub" ] && echo "$2" >"$S/endpoint"; echo "$p $2" >>"$S/eplog"; shift 2 ;;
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
		# a station's bytes received: the file strx («<key> <bytes>» lines), else 5
		awk '$1 != "'"$hub"'" { print $1 }' "$S/peers" | while read -r k; do
			echo "$k $(awk -v k="$k" '$1 == k { n = $2 } END { print (n == "") ? 5 : n }' "$UHWG_ROOT/strx" 2>/dev/null || echo 5) 6"
		done ;;
	esac ;;
esac
"""

IP_STUB = r"""#!/bin/sh
case "$*" in
"link add dev wg0 type wireguard") mkdir -p "$UHWG_ROOT/sys/class/net/wg0" ;;
"link del dev wg0") echo del >>"$UHWG_ROOT/linkdel.log"; rm -f "$UHWG_ROOT/wgstate/peers"; rmdir "$UHWG_ROOT/sys/class/net/wg0" 2>/dev/null || exit 1 ;;
"-4 route show dev eth0") cat "$UHWG_ROOT/route" 2>/dev/null ;;
"-4 route get "*) cat "$UHWG_ROOT/routeto_$4" 2>/dev/null ;;
"-6 -o address show scope global") cat "$UHWG_ROOT/v6addr" 2>/dev/null ;;
"-o address show scope global") cat "$UHWG_ROOT/addrs" 2>/dev/null ;;
"route replace "* | "route del "*) echo "$*" >>"$UHWG_ROOT/routes.log" ;;
"address add "*) echo "$3" >>"$UHWG_ROOT/addresses.log" ;;
"address del "*) echo "-$3" >>"$UHWG_ROOT/addresses.log" ;;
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
            f.write(f"{name} {time.monotonic()}\\n")
    return h
signal.signal(signal.SIGUSR1, note("USR1"))
signal.signal(signal.SIGUSR2, note("USR2"))
open(log, "a").close()
while True:
    time.sleep(0.1)
"""
# uh.sh with a `kill` that comes back when the stand-in above has written the signal down (uh.sh's own path in UH_LIB_REAL).
# Two signals that wait for a stalled process are delivered by their numbers, USR1 before USR2, whatever was sent first.
KILL_WAITS = """
. "$UH_LIB_REAL"
kill() {
	local log had n
	log=$UHWG_ROOT/udhcpc.signals
	had=$(wc -l <"$log")
	command kill "$@" || return
	[ "$2" = "$(cat "$UHWG_ROOT/var/run/udhcpc.eth0.pid" 2>/dev/null)" ] || return 0
	n=0
	while [ "$(wc -l <"$log")" -le "$had" ] && [ $n -lt 300 ]; do
		sleep 0.1
		n=$((n + 1))
	done
	return 0
}
"""


class Meet:
    """The rendezvous (tools/meet_worker/worker.js in the station's repository): id -> record, first token wins."""

    def __init__(self):
        self.records, self.tokens, self.puts, self.gets = {}, {}, [], []
        self.passes, self.removed, self.removed_asks = {}, {}, []  # /v1/cam/<id>/removed (the camera's cloud pass)
        # the mailbox (box.js): every look as (id, body); what it answers
        self.looks, self.letters, self.gone, self.words = [], [], set(), set()
        self.force_gone = None  # a faulty cloud: these, whatever the camera said
        self.ask = False  # a station left the camera's group: «ask now», until a look says what the camera holds
        self.gone_first = False
        self.whole = False  # every PC of the group said its key and the camera holds each by name (group.js heard)
        self.silent = False  # the cloud does not answer (its answer is lost)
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

            def do_POST(self):
                parts = self.path.split("/")
                secret = (self.headers.get("authorization") or "").removeprefix("Bearer ").strip()
                body = json.loads(self.rfile.read(int(self.headers.get("content-length") or 0)))
                if len(parts) != 4 or parts[1:3] != ["v1", "look"] or len(secret) < 20:
                    return self._send(404, {"error": "not found"})
                proof = hashlib.sha256(f"uh-meet-hub-2\n{secret}\n{body.get('key')}".encode()).hexdigest()[:32]
                if proof != parts[3]:
                    return self._send(403, {"error": "id"})
                meet.looks.append((parts[3], body))
                if meet.silent:
                    return self._send(503, {"error": "down"})
                answer = {"ip": "198.51.100.20", "letters": [x for x in meet.letters if x["from"] in body.get("want", [])]}
                if "have" in body:
                    meet.ask = False
                elif meet.ask:
                    answer["ask"] = True
                # the order of the real service (box.js): «bound», then «gone»; gone_first = the other way round.
                # Who goes as the service decides it (group.js whoGoes): nobody while «fly», and only when somebody
                # with a tunnel end stays.
                held = set(body.get("have", [])) | set(body.get("keys", []))
                gone = sorted(n for n in held if n in meet.gone)
                if body.get("fly") or not gone or all(n in meet.gone for n in body.get("have", [])):
                    gone = None
                if meet.force_gone is not None and "have" in body:
                    gone = meet.force_gone
                if gone and meet.gone_first:
                    answer["gone"] = gone
                if body.get("word"):
                    answer["bound"] = body["word"] in meet.words
                if gone and not meet.gone_first:
                    answer["gone"] = gone
                if meet.whole and "have" in body and not body.get("fly"):
                    answer["whole"] = True
                return self._send(200, answer)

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
        (self.root / "boot_id").write_text("boot-1\n")
        self.meet = Meet()
        self.addCleanup(self.meet.close)
        self.addCleanup(shutil.rmtree, self.root, True)

    def run_uhwg(self, *args, stdin="", clock=None, env_extra=None):
        env = dict(os.environ, UHWG_ROOT=str(self.root), PATH=f"{self.bin}{os.pathsep}{os.environ['PATH']}")
        env.update(UH_ROOT=str(self.root), UHWG_BOOT=str(self.root / "boot_id"))
        env["UHWG_KEYS"] = f"{os.environ.get('UHWG_SH', 'sh')} {UHKEYS}"
        env["UHU_LOCK"] = str(self.root / "tmp/uhupgrade.lock")
        if (self.root / "udhcpc.signals").exists():
            (self.root / "uh-kill-waits.sh").write_text(KILL_WAITS, newline="\n")
            env.update(UH_LIB=str(self.root / "uh-kill-waits.sh"), UH_LIB_REAL=os.environ["UH_LIB"])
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
        self.date_still()  # the handshake and the look at it fall into one second, always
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
            got = [x.split() for x in self.signals.read_text().splitlines()] if self.signals.exists() else []
            if len(got) >= len(want):
                break
            time.sleep(0.1)
        for (first, at), (then, after) in zip(got, got[1:]):
            if (first, then) == ("USR2", "USR1"):
                self.assertGreaterEqual(float(after) - float(at), 0.9, "the lease is given back first, a second for it")
        return [name for name, _at in got]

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
        (self.root / "wgstate/peers").unlink(missing_ok=True)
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

    def date_still(self, at=1_800_000_000):
        """The camera's wall clock stands still: «how long ago» is exact, whatever second the test runs in."""
        path = self.bin / "date"
        path.write_text(f'#!/bin/sh\n[ "$1" = +%s ] && echo {at} || exec {shutil.which("date")} "$@"\n', newline="\n")
        path.chmod(0o755)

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

    # --- direct tunnels (plan «прямі тунелі», PR 2) --------------------------------------------------------------------
    def direct(self, peers=None, hub=True, up=True, clock=100):
        """A camera in a group with direct tunnels: its second address, a station list."""
        cfg = self.config() if hub else f"listen=51848\nkeepalive=15\nmeet={self.meet.url}\n"
        self.assertEqual(self.run_uhwg("set", stdin=cfg + "address=10.72.0.9/32\n").returncode, 0)
        peers = peers if peers is not None else f"peer={ST1} 10.64.0.5/32 {ST1_ID} -\npeer={ST2} 10.64.0.6/32 {ST2_ID} -\n"
        self.assertEqual(self.run_uhwg("peer", "set", stdin=peers, clock=clock).returncode, 0)
        if up:
            self.run_uhwg("up", clock=clock)

    def box_id(self):
        secret = (self.root / "etc/uhyliant/box.token").read_text()
        return hashlib.sha256(f"uh-meet-hub-2\n{secret}\n{CAMERA_PUB}".encode()).hexdigest()[:32]

    def fc(self, word, at, fly=None):
        (self.root / "tmp").mkdir(exist_ok=True)
        (self.root / "tmp/uhagent.armed").write_text(f"armed={word}\nat={at}\n" + ("" if fly is None else f"fly={fly}\n"))

    def station_note(self, node, armed, at):
        (self.root / "tmp").mkdir(exist_ok=True)
        (self.root / f"tmp/uh_station.{node}").write_text(f"at={at}\narmed={armed}\nstation=10.64.0.5\n")

    def station_rx(self, **bytes_by_key):
        self.put("strx", "\n".join(f"{k} {v}" for k, v in bytes_by_key.items()))

    def tried(self, key):
        try:
            lines = (self.root / "wgstate/eplog").read_text().split("\n")
        except OSError:
            return []
        return [x.split()[1] for x in lines if x.startswith(key + " ")]

    def letter(self, sender, ip="203.0.113.77", port=51850, **more):
        return {"from": sender, "rec": {"v": 1, "port": port, **more}, "ip": ip, "at": 1}

    def test_a_stations_route_names_the_cameras_address_of_the_same_network(self):
        peers = f"peer={ST1} 10.64.0.5/32 - -\npeer={ST2} 10.47.0.9/32 - -\npeer={ST3} 10.99.0.1/32 - -\n"
        self.direct(peers)
        routes = (self.root / "routes.log").read_text().split("\n")
        self.assertIn("route replace 10.64.0.5/32 dev wg0 src 10.72.0.9", routes)
        self.assertIn("route replace 10.47.0.9/32 dev wg0 src 10.47.1.0", routes, "the group's old network: its old address")
        self.assertIn("route replace 10.99.0.1/32 dev wg0", routes, "no address of that network: as before")
        self.assertEqual((self.root / "addresses.log").read_text().split(), ["10.47.1.0/16", "10.72.0.9/32"])

    def test_status_says_what_the_camera_can_and_a_line_per_station(self):
        self.direct()
        self.put("at_-", "")
        out = self.run_uhwg("status", clock=100).stdout
        for line in ("api=2", f"box={self.box_id()}", "door=open", "pending=no", "renew=no", "peers=2"):
            self.assertIn(line + "\n", out)
        self.assertRegex(out, rf"station={N1} address=10\.64\.0\.5/32 handshake=\d+ rx=5 endpoint=-\n")
        self.assertEqual(self.run_uhwg("status").stdout.count("station="), 2)

    def test_one_look_writes_the_cameras_record_and_reads_every_stations_letter(self):
        self.direct()
        self.put("addrs", "2: eth0    inet 192.168.50.10/24 brd 192.168.50.255 scope global eth0")
        self.meet.letters = [self.letter(ST1_ID, lan=["192.168.50.20"]), self.letter("ff" * 16, ip="203.0.113.99")]
        self.run_uhwg("look", clock=100)
        box, body = self.meet.looks[-1]
        self.assertEqual(box, self.box_id(), "the id proves itself: made from the camera's own secret and key")
        self.assertEqual(body["key"], CAMERA_PUB)
        self.assertEqual(sorted(body["want"]), [ST1_ID, ST2_ID])
        self.assertEqual(body["rec"], {"v": 1, "port": 51848, "v6": [], "lan": ["192.168.50.10"]})
        self.assertEqual(sorted(body["have"]), sorted([HN, N1, N2]), "on the ground: who has to go, in the same call")
        self.assertEqual(len((self.root / "etc/uhyliant/box.token").read_text()), 48)
        # the letter's addresses are tried at the next turn; a letter of nobody we keep is nothing
        self.run_uhwg("watch-turn", clock=101)
        self.assertEqual(self.peers_now()[ST1][1], "203.0.113.77:51850")
        self.assertEqual(self.peers_now()[ST2][1], "-")
        self.assertEqual(sorted(p.name for p in (self.root / "var/run").glob("uhwg.ep.*")), [f"uhwg.ep.{ST1_ID}"])
        # next to the camera (it answers ARP on the camera's own network): that address first
        self.put("routeto_192.168.50.20", "192.168.50.20 dev eth0  src 192.168.50.10")
        self.put("arp_192.168.50.20", "")
        (self.root / "var/run/uhwg.stp").unlink()
        self.run_uhwg("watch-turn", clock=130)
        self.assertEqual(self.peers_now()[ST1][1], "192.168.50.20:51850")
        # it answers there: left alone from now on, whatever else its letter names
        self.put("at_192.168.50.20:51850", "")
        for t in range(131, 200):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.tried(ST1)[-1], "192.168.50.20:51850")
        self.assertEqual(self.tried(ST1).count("192.168.50.20:51850"), 1)

    def test_a_station_whose_heartbeat_stopped_is_searched_for_at_once_on_every_address(self):
        here, moved = "198.51.100.7:51850", "203.0.113.77:51850"
        self.direct(f"peer={ST1} 10.64.0.5/32 {ST1_ID} {here}\npeer={ST2} 10.64.0.6/32 {ST2_ID} -\n")
        self.put("hub_at", "192.0.2.1:51847")
        self.put(f"at_{here}", "")
        self.meet.letters = [self.letter(ST1_ID, ip="203.0.113.77")]
        for t in range(100, 104):  # its heartbeat through the tunnel
            self.station_rx(**{ST1: 1000 + t})
            self.put("rx", str(t))
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.tried(ST1), [here], "a live station is never touched (once: when it was written)")
        (self.root / "wgstate/eplog").unlink()
        looks = len(self.meet.looks)
        for t in range(104, 107):  # quiet: lost 3 s after its last byte
            self.put("rx", str(t))
            self.run_uhwg("watch-turn", clock=t)
        tried = self.tried(ST1)
        self.assertEqual(set(tried), {here, moved}, "every address in the one pass")
        self.assertEqual(self.peers_now()[ST1][1], here, "the one that worked last stays set")
        self.assertEqual(len(self.meet.looks), looks + 1, "and the mailbox is asked at once")
        # the mailbox at the fast pace while it is lost: every 3 s in the first minute
        for t in range(107, 119):
            self.put("rx", str(t))
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(len(self.meet.looks), looks + 5)
        self.assertGreaterEqual(len(self.tried(ST1)), len(tried) + 12, "a pass every second")
        self.assertEqual(self.state("endpoint"), "192.0.2.1:51847", "the hub, alive, is left alone")
        # back: nothing more is tried, and the mailbox goes to its quiet pace (with a station connected: 10 s on the
        # ground, 60 s in a flight)
        self.station_rx(**{ST1: 5000})
        self.run_uhwg("watch-turn", clock=119)
        tried, looks = len(self.tried(ST1)), len(self.meet.looks)
        for t in range(120, 170):
            self.station_rx(**{ST1: 5000 + t})
            self.put("rx", str(t))
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(len(self.tried(ST1)), tried)
        self.assertLessEqual(len(self.meet.looks), looks + 6)

    def test_the_camera_takes_away_who_is_no_longer_in_its_group(self):
        """One act: the tunnel, the SSH key, the agent's control slot, the note, the boot agent's file. Never armed."""
        self.direct()
        keys = self.root / "etc/uhyliant/station_keys"
        keys.write_text(f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAtwo uh-{N2}\n")
        (self.root / "tmp/uhagent.keys").mkdir(parents=True)
        self.station_note(N1, 0, 100)
        (self.root / "etc/uhagent.boot").write_text(f"key={'0' * 32}\nowner={N1}\n")
        self.meet.gone = {N1}
        # some station says «armed», or does not know: nobody is even asked about
        for word in (1, "u"):
            self.station_note(N2, word, 100)
            self.run_uhwg("look", clock=100)
            self.assertNotIn(False, [b["fly"] for _, b in self.meet.looks if "have" in b], word)
        # the flight controller itself says «armed»: the same, whatever the notes say
        self.station_note(N2, 0, 100)
        self.fc(1, 100)
        self.run_uhwg("look", clock=100)
        self.assertNotIn(False, [b.get("fly", False) for _, b in self.meet.looks if "have" in b])
        self.assertEqual(set(self.peers_now()), {ST1, ST2})
        # …«disarmed»: its word goes before a note that does not know
        self.station_note(N2, "u", 100)
        self.fc(0, 100)
        self.run_uhwg("look", clock=100)
        self.assertEqual(sorted(self.meet.looks[-1][1]["have"]), sorted([HN, N1, N2]))
        self.assertEqual(sorted(self.meet.looks[-1][1]["keys"]), sorted([N1, N2]))
        self.assertNotIn("fly", self.meet.looks[-1][1])
        self.assertEqual(set(self.peers_now()), {ST2})
        self.assertEqual([x.split()[0] for x in self.kept() if x], [ST2])
        self.assertEqual(keys.read_text(), f"ssh-ed25519 AAAAtwo uh-{N2}\n")
        self.assertEqual((self.root / "etc/dropbear/authorized_keys").read_text(), f"ssh-ed25519 AAAAtwo uh-{N2}\n")
        self.assertEqual((self.root / f"tmp/uhagent.keys/gone-{N1}").read_text(), f"gone={N1}\n")
        self.assertFalse((self.root / f"tmp/uh_station.{N1}").exists())
        self.assertFalse((self.root / "etc/uhagent.boot").exists(), "that station wrote it")

    def test_the_word_for_the_agent_is_written_under_a_name_the_agent_never_reads(self):
        """The agent looks at its folder at any moment: a file still being written has a name that begins with a dot
        (no agent ever read those) and is renamed when whole."""
        self.direct()
        keys = self.root / "etc/uhyliant/station_keys"
        keys.write_text(f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAtwo uh-{N2}\n")
        folder = self.root / "tmp/uhagent.keys"
        folder.mkdir(parents=True)
        moves = self.root / "moves"
        real = shutil.which("mv")
        (self.bin / "mv").write_text(f'#!/bin/sh\necho "$@" >>"{moves}"\nexec "{real}" "$@"\n')
        (self.bin / "mv").chmod(0o755)
        self.meet.gone = {N1}
        self.station_note(N2, 0, 100)
        self.fc(0, 100)
        self.run_uhwg("look", clock=100)
        self.assertEqual((folder / f"gone-{N1}").read_text(), f"gone={N1}\n")
        mine = [line.split() for line in moves.read_text().splitlines() if "uhagent.keys" in line]
        self.assertEqual(len(mine), 1, mine)
        source, target = mine[0][-2], mine[0][-1]
        self.assertTrue(source.rsplit("/", 1)[-1].startswith("."), source)
        self.assertEqual(target.rsplit("/", 1)[-1], f"gone-{N1}")
        self.assertEqual([p.name for p in folder.iterdir()], [f"gone-{N1}"], "nothing else is left there")
        self.assertIn("renew=yes", self.run_uhwg("status", clock=100).stdout)
        self.assertEqual(self.state("endpoint"), "192.0.2.1:51847", "the hub is never the cloud's to take")
        # the camera looks again at once: the cloud keeps what it has now (the owner's «доступ забрано ✓»)
        self.fc(0, 101)
        self.run_uhwg("watch-turn", clock=101)
        self.assertEqual(sorted(self.meet.looks[-1][1]["have"]), sorted([HN, N2]))
        self.assertEqual(self.meet.looks[-1][1]["keys"], [N2])
        # then every 2 min on the ground, not at every turn
        asked = len([1 for _, b in self.meet.looks if "have" in b])
        for t in range(102, 220):
            self.fc(0, t)
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(len([1 for _, b in self.meet.looks if "have" in b]), asked)
        self.fc(0, 222)
        self.run_uhwg("watch-turn", clock=222)
        self.assertEqual(len([1 for _, b in self.meet.looks if "have" in b]), asked + 1)

    def test_a_camera_switched_on_with_nobody_connected_still_takes_away(self):
        self.direct()
        self.meet.gone = {N2}
        self.run_uhwg("watch-turn", clock=200)  # no note of any station, no agent: on the ground
        self.assertEqual(set(self.peers_now()), {ST1})

    def test_a_second_pc_behind_one_router_its_own_addresses_keep_its_own_port(self):
        """The router gave that PC another port than the one it listens on: the public address gets the router's, the
        PC's own addresses (its network, IPv6) the PC's."""
        self.direct()
        self.meet.letters = [self.letter(ST1_ID, port=51849, lan=["192.168.50.20"], v6=["2001:db8::20"], **{"in": 51847})]
        self.run_uhwg("look", clock=100)
        points = (self.root / f"var/run/uhwg.ep.{ST1_ID}").read_text().split()
        self.assertEqual(sorted(points), ["192.168.50.20:51847", "203.0.113.77:51849", "[2001:db8::20]:51847"])

    def test_a_letter_cannot_make_the_camera_take_anybody_away(self):
        self.direct()
        self.meet.letters = [self.letter(ST1_ID, gone=[N2])]
        self.run_uhwg("look", clock=100)
        self.assertEqual(set(self.peers_now()), {ST1, ST2})

    def door(self, clock=5, **direct):
        self.put("defroute", "default via 192.168.1.1 dev eth0")
        self.direct(up=False, clock=clock, **direct)
        self.run_uhwg("boot", clock=clock)
        self.run_uhwg("up", clock=clock)

    def closed(self):
        return self.run_uhwg("door-closed").returncode == 0

    def test_at_power_on_nobody_is_let_in_before_the_cloud_said_who_has_to_go(self):
        self.meet.gone = {N1}
        self.door()
        self.assertTrue(self.closed())
        self.assertIn("door=closed", self.run_uhwg("status", clock=5).stdout)
        self.assertEqual(self.peers_now(), {}, "no station in the tunnel yet")
        self.assertEqual(self.state("endpoint"), "192.0.2.1:51847", "the group's PC as before")
        self.run_uhwg("watch-turn", clock=6)
        self.assertFalse(self.closed())
        self.assertEqual(set(self.peers_now()), {ST2}, "gone before anybody is let in")
        self.assertEqual(sorted(self.meet.looks[0][1]["have"]), sorted([HN, N1, N2]))
        # a restart of the link later in the same boot never closes it again
        self.run_uhwg("boot", clock=50)
        self.assertFalse(self.closed())

    def test_a_silent_cloud_opens_the_door_after_10_s(self):
        self.meet.close()
        self.door()
        for t in range(6, 16):
            self.run_uhwg("watch-turn", clock=t)
            self.assertTrue(self.closed(), t)
        self.run_uhwg("watch-turn", clock=16)
        self.assertFalse(self.closed())
        self.assertEqual(set(self.peers_now()), {ST1, ST2}, "a closed cloud must not ground the drone")

    def test_no_internet_to_ask_over_opens_the_door_in_5_s(self):
        self.meet.close()
        self.door()
        (self.root / "defroute").unlink()
        self.run_uhwg("watch-turn", clock=9)
        self.assertTrue(self.closed())
        self.run_uhwg("watch-turn", clock=10)
        self.assertFalse(self.closed())
        self.assertEqual(set(self.peers_now()), {ST1, ST2})

    def door_in_flight(self, clock=5):
        """The camera restarts with this flight's mark on its flash."""
        self.put("defroute", "default via 192.168.1.1 dev eth0")
        self.direct(up=False, clock=clock)
        (self.root / "etc/uhyliant/flying").write_text("")
        self.run_uhwg("boot", clock=clock)
        self.run_uhwg("up", clock=clock)

    def test_a_camera_that_restarted_in_flight_asks_nobody(self):
        self.meet.gone = {N1}
        self.door_in_flight()
        self.assertFalse(self.closed())
        self.assertEqual(set(self.peers_now()), {ST1, ST2}, "everybody as before, at once")

    def test_after_a_restart_in_flight_nobody_is_taken_away_and_nothing_is_written(self):
        """No note yet, no agent yet (the first seconds of the new boot): the mark alone says «not on the ground»."""
        self.meet.gone = {N1}
        self.door_in_flight()
        for t in range(6, 40):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(set(self.peers_now()), {ST1, ST2})
        said = [b for _, b in self.meet.looks if "have" in b]
        self.assertEqual([b.get("fly") for b in said], [True], "what it holds is said once, as flown: nobody is asked to go")
        self.assertEqual(self.run_uhwg("apply", stdin=self.written(), clock=40).returncode, 3)
        self.assertEqual(self.run_uhwg("peer", "set", stdin=f"peer={ST1} 10.64.0.5/32 - -\n", clock=40).returncode, 3)
        self.assertEqual(self.run_uhwg("restart", clock=40).returncode, 3)
        self.assertIn("flying=yes", self.run_uhwg("status", clock=40).stdout)
        # the pilot is back and lands: the flight controller says «disarmed», the removed one goes now
        self.fc(0, 50)
        self.run_uhwg("watch-turn", clock=50)
        self.assertIn("flying=no", self.run_uhwg("status", clock=50).stdout)
        for t in range(51, 64):
            self.fc(0, t)
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(set(self.peers_now()), {ST2})

    def test_the_pilots_link_lost_in_the_air_nobody_is_taken_away(self):
        """Armed, then every note and the agent's word grow old (the link is gone for minutes): still this flight."""
        self.direct()
        self.meet.gone = {N1}
        self.fc(1, 100)
        self.station_note(N2, 1, 100)
        self.run_uhwg("watch-turn", clock=100)
        for t in range(101, 500, 7):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(set(self.peers_now()), {ST1, ST2})
        said = [b.get("fly") for _, b in self.meet.looks if "have" in b]
        self.assertTrue(said and set(said) == {True}, said)
        self.assertLessEqual(len(said), 5, "at the calm pace")
        self.assertEqual(self.run_uhwg("apply", stdin=self.written(), clock=500).returncode, 3)

    def test_a_not_armed_from_before_the_take_off_does_not_take_the_mark_off(self):
        self.direct()
        mark = self.root / "etc/uhyliant/flying"
        self.station_note(N1, 0, 100)
        self.fc(1, 110)
        self.run_uhwg("watch-turn", clock=110)
        self.assertTrue(mark.exists())
        self.run_uhwg("watch-turn", clock=118)  # the link is lost: the agent's word is old, the note is not yet
        self.assertTrue(mark.exists())
        self.station_note(N1, 0, 130)
        self.run_uhwg("watch-turn", clock=131)
        self.assertFalse(mark.exists(), "said after it")

    def upgrade(self, code):
        """Stands for `uhupgrade forget`: the settings packed with the first copy of the firmware."""
        path = self.root / "usr/bin/uhupgrade"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f'#!/bin/sh\necho "$*" >>"{self.root}/upgrade"\nexit {code}\n')
        path.chmod(0o755)

    def test_cleared_is_said_only_when_the_packed_settings_are_gone_too(self):
        for code, answer, stays in ((5, 5, True), (1, 4, False), (0, 0, False)):
            with self.subTest(code):
                self.direct()
                conf = self.root / "etc/uhyliant/wg.conf"
                self.assertTrue(conf.exists())
                self.upgrade(code)
                self.assertEqual(self.run_uhwg("clear", clock=100).returncode, answer)
                self.assertEqual(conf.exists(), stays)
                self.assertEqual((self.root / "upgrade").read_text().split("\n")[0], "forget")

    def test_nobody_is_taken_away_while_a_new_firmware_is_on_trial(self):
        """The camera goes on naming what it holds, does it after the trial by itself, and only then says that it is done."""
        for closed, code in ((False, 5), (True, 5), (False, 1), (False, 127)):
            with self.subTest("the door is closed" if closed else "the door is open", code=code):
                self.setUp()
                self.upgrade(code)
                keys = self.root / "etc/uhyliant/station_keys"
                held = f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAtwo uh-{N2}\n"
                keys.write_text(held)
                self.meet.gone = {N1}
                if closed:
                    self.door(clock=99)
                else:
                    self.direct()
                self.fc(0, 100)
                self.run_uhwg("look", clock=100)
                self.assertEqual(keys.read_text(), held)
                self.assertIn(ST1, self.peers_now())
                self.upgrade(0)
                asked = len(self.meet.looks)
                for clock in range(101, 235, 3):
                    self.fc(0, clock)
                    self.run_uhwg("watch-turn", clock=clock)
                again = [b for _, b in self.meet.looks[asked:] if "have" in b]
                self.assertIn(N1, again[0]["keys"], "still named, so the cloud says it again")
                self.assertIn(N1, again[0]["have"])
                self.assertEqual(keys.read_text(), f"ssh-ed25519 AAAAtwo uh-{N2}\n")
                self.assertEqual(set(self.peers_now()), {ST2})
                self.assertNotIn(N1, again[-1]["keys"])

    def test_a_key_that_uhkeys_does_not_take_away_is_still_named(self):
        self.direct()
        keys = self.root / "etc/uhyliant/station_keys"
        keys.write_text(f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAtwo uh-{N2}\n")
        self.upgrade(0)  # «not now» comes only to uhkeys
        path = self.root / "usr/bin/uhupgrade"
        path.write_text(f'#!/bin/sh\necho x >>"{self.root}/n"\n[ "$(wc -l <"{self.root}/n")" = 1 ] || exit 5\n')
        self.meet.gone = {N1}
        self.fc(0, 100)
        self.run_uhwg("look", clock=100)
        self.assertIn(f"uh-{N1}", (self.root / "etc/dropbear/authorized_keys").read_text())
        self.fc(0, 101)
        self.run_uhwg("watch-turn", clock=101)
        self.assertIn(N1, self.meet.looks[-1][1]["keys"])

    def test_a_preparation_whose_list_has_a_key_less(self):
        """Asked before anything is written: not now = 5, failed = 1, nothing changed. Nobody has to go: written as ever."""
        ours, stale = f"ssh-ed25519 AAAAone uh-{N1}\n", "ssh-ed25519 AAAAstale\n"
        for code, answer in ((5, 5), (1, 1), (0, 0)):
            for more in (stale, ""):
                with self.subTest(forget=code, goes=bool(more)):
                    self.setUp()
                    self.direct()
                    auth = self.root / "etc/dropbear/authorized_keys"
                    auth.parent.mkdir(parents=True, exist_ok=True)
                    keys = self.root / "etc/uhyliant/station_keys"
                    for path in (keys, auth):
                        path.write_text(ours + more)
                    self.upgrade(code)
                    self.fc(0, 100)
                    files = [self.root / "etc/uhyliant" / name for name in ("wg.conf", "wg.peers", "station_keys")]
                    before = [path.read_text() for path in (*files, auth)]
                    done = self.run_uhwg("apply", stdin=self.written(), clock=100)
                    self.assertEqual(done.returncode, answer if more else 0, done.stderr)
                    if done.returncode:
                        self.assertEqual([path.read_text() for path in (*files, auth)], before)
                        self.assertFalse((self.root / "etc/uhyliant/wg.pending").exists())
                        self.assertNotIn("no room", done.stderr)
                    else:
                        self.assertEqual([line.split()[1] for line in auth.read_text().splitlines()], ["AAAAone", "AAAAthree"])

    def test_a_mark_nobody_confirms_for_ten_minutes_is_taken_off(self):
        """The battery was pulled while armed: the next power-on finds the mark and nobody ever says «armed» again."""
        self.door_in_flight()
        mark = self.root / "etc/uhyliant/flying"
        self.run_uhwg("watch-turn", clock=599)
        self.assertTrue(mark.exists())
        self.run_uhwg("watch-turn", clock=600)
        self.assertFalse(mark.exists())
        # … and one said in this boot counts from when it was said last
        self.fc(1, 700)
        self.run_uhwg("watch-turn", clock=700)
        self.run_uhwg("watch-turn", clock=1299)
        self.assertTrue(mark.exists())
        self.run_uhwg("watch-turn", clock=1300)
        self.assertFalse(mark.exists())

    def test_where_armed_cannot_be_asked_the_pilot_holding_the_controls_is_the_flight(self):
        self.direct()
        mark = self.root / "etc/uhyliant/flying"
        self.fc("u", 100, fly=0)
        self.run_uhwg("watch-turn", clock=100)
        self.assertFalse(mark.exists(), "an agent that never had the controls says nothing about a flight")
        self.fc("u", 101, fly=1)
        self.run_uhwg("watch-turn", clock=101)
        self.assertTrue(mark.exists())
        self.assertEqual(self.run_uhwg("apply", stdin=self.written(), clock=101).returncode, 3)
        self.meet.gone = {N1}
        # the camera restarts in flight: the new agent has no controls yet, the mark stays; nobody goes
        (self.root / "var/run/uhwg.flown").unlink()
        for t in range(110, 140):
            self.fc("u", t, fly=0)
            self.run_uhwg("watch-turn", clock=t)
        self.assertTrue(mark.exists())
        self.assertEqual(set(self.peers_now()), {ST1, ST2})
        # the pilot takes the controls again, lands, lets them go: over
        self.fc("u", 140, fly=1)
        self.run_uhwg("watch-turn", clock=140)
        self.fc("u", 141, fly=0)
        (self.root / "tmp/uhagent.heard").write_text("at=141\n")  # his station said it
        self.run_uhwg("watch-turn", clock=141)
        self.assertFalse(mark.exists())

    def test_another_agent_in_flight_does_not_end_it(self):
        """The link is lost, the agent dies and a new one starts, without the controls: nobody let them go."""
        self.direct()
        mark = self.root / "etc/uhyliant/flying"
        self.fc("u", 100, fly=1)
        (self.root / "tmp/uhagent.heard").write_text("at=100\n")
        self.run_uhwg("watch-turn", clock=100)
        self.fc("u", 200, fly=0)
        self.run_uhwg("watch-turn", clock=200)
        self.assertTrue(mark.exists())

    def test_disarmed_and_then_the_link_lost_with_the_flight_screen_open(self):
        """The agent says «fly» for ever then: no new mark of a flight."""
        self.direct()
        mark = self.root / "etc/uhyliant/flying"
        self.fc(0, 100)
        (self.root / "tmp/uhagent.heard").write_text("at=100\n")
        self.run_uhwg("watch-turn", clock=100)
        for t in (104, 300):
            self.fc("u", t, fly=1)
            self.run_uhwg("watch-turn", clock=t)
        self.assertFalse(mark.exists())

    def test_a_mark_that_cannot_be_saved_is_said_and_the_running_camera_still_refuses(self):
        self.direct()
        mark = self.root / "etc/uhyliant/flying"
        os.chmod(self.root / "etc/uhyliant", 0o500)  # no room: nothing new can be written there
        try:
            self.fc(1, 100)
            self.run_uhwg("watch-turn", clock=100)
            self.run_uhwg("watch-turn", clock=101)
            if os.geteuid() != 0:
                self.assertFalse(mark.exists())
                self.assertIn("flying=unsaved", self.run_uhwg("status", clock=101).stdout)
                self.assertEqual(self.run_uhwg("restart", clock=101).returncode, 3, "the running camera knows anyway")
        finally:
            os.chmod(self.root / "etc/uhyliant", 0o700)
        self.fc(1, 102)
        self.run_uhwg("watch-turn", clock=102)
        self.assertTrue(mark.exists(), "tried again at every turn")
        self.assertIn("flying=yes", self.run_uhwg("status", clock=102).stdout)

    def test_the_word_and_who_has_to_go_come_in_one_answer(self):
        """The first look after a preparation carries the cloud's word and the stations the camera has."""
        for gone_first in (False, True):
            with self.subTest(gone_first=gone_first):
                self.meet.gone_first = gone_first
                self.meet.gone, self.meet.words, self.meet.looks = {N2}, {"ab" * 16}, []
                self.direct()
                self.put("etc/uhyliant/meet.word", "ab" * 16)
                (self.root / "log").unlink(missing_ok=True)
                self.run_uhwg("look", clock=100)
                self.assertIn("word", self.meet.looks[-1][1])
                self.assertIn("have", self.meet.looks[-1][1])
                self.assertEqual(set(self.peers_now()), {ST1}, "the one who has to go is gone")
                self.assertFalse((self.root / "etc/uhyliant/meet.word").exists())

    def test_the_word_and_who_has_to_go_in_one_answer_at_the_door(self):
        self.meet.gone, self.meet.words = {N1}, {"cd" * 16}
        self.put("defroute", "default via 192.168.1.1 dev eth0")
        self.direct(up=False, clock=5)
        self.put("etc/uhyliant/meet.word", "cd" * 16)
        self.run_uhwg("boot", clock=5)
        self.run_uhwg("up", clock=5)
        self.run_uhwg("watch-turn", clock=6)
        self.assertFalse(self.closed())
        self.assertEqual(set(self.peers_now()), {ST2})

    def test_a_look_that_fails_at_the_door_is_asked_again_every_3_s(self):
        """The camera's clock is wrong at power-on (the certificate is refused) and is set a few seconds later."""
        self.meet.gone = {N1}
        self.door()
        real = self.bin / "curl.real"
        real.write_text(f'#!/bin/sh\n[ -e "$UHWG_ROOT/clock_wrong" ] && exit 60\nexec {shutil.which("curl")} "$@"\n', newline="\n")
        real.chmod(0o755)
        real.rename(self.bin / "curl")
        self.put("clock_wrong", "")
        for t in (6, 7, 8):
            self.run_uhwg("watch-turn", clock=t)
        self.assertTrue(self.closed())
        (self.root / "clock_wrong").unlink()
        for t in (9, 10, 11, 12):
            self.run_uhwg("watch-turn", clock=t)
        self.assertFalse(self.closed())
        self.assertEqual(set(self.peers_now()), {ST2}, "asked again inside the 10 s, gone before anybody is let in")

    def test_no_station_list_no_door(self):
        self.put("defroute", "default via 192.168.1.1 dev eth0")
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("boot", clock=5)
        self.assertFalse(self.closed(), "a camera of today: nothing changes")

    def test_the_door_opens_by_itself_when_nobody_opened_it(self):
        """S50dropbear and S97uhagent wait for the door at most 30 s: a broken watch never locks a camera."""
        self.door()
        self.assertTrue(self.closed())
        self.run_uhwg("door-wait", "1")
        self.assertFalse(self.closed())
        self.assertEqual(set(self.peers_now()), {ST1, ST2})

    def test_the_mark_in_flight_is_written_when_armed_and_removed_when_disarmed(self):
        self.direct()
        mark = self.root / "etc/uhyliant/flying"
        self.run_uhwg("watch-turn", clock=100)
        self.assertFalse(mark.exists(), "nobody knows: nothing")
        self.fc(1, 101)
        self.run_uhwg("watch-turn", clock=101)
        self.assertTrue(mark.exists())
        self.run_uhwg("watch-turn", clock=120)  # the agent went silent (the link): the mark stays
        self.assertTrue(mark.exists())
        self.fc(0, 130)
        self.run_uhwg("watch-turn", clock=130)
        self.assertFalse(mark.exists())
        # the flight controller cannot be asked: the stations' notes
        self.station_note(N1, 1, 200)
        self.run_uhwg("watch-turn", clock=200)
        self.assertTrue(mark.exists())
        self.station_note(N1, 0, 300)
        self.run_uhwg("watch-turn", clock=300)
        self.assertFalse(mark.exists())

    def written(self, extra="", by=N1, keys=True):
        text = self.config() + "address=10.72.0.9/32\n"
        text += f"peer={ST1} 10.64.0.5/32 {ST1_ID} 198.51.100.7:51850\npeer={ST3} 10.64.0.7/32 {ST3_ID} -\n"
        if keys:
            text += f"sshkey=ssh-ed25519 AAAAone uh-{N1}\nsshkey=ssh-ed25519 AAAAthree uh-{N3}\n"
        return text + f"by={by}\n" + extra

    def before_apply(self):
        """A camera of today: the hub's config, one station, one SSH key."""
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("peer", "set", stdin=f"peer={ST1} 10.48.0.2/32 - -\n", clock=100)
        (self.root / "etc/uhyliant/station_keys").write_text(f"ssh-ed25519 AAAAone uh-{N1}\n")
        self.run_uhwg("up", clock=100)
        return {n: (self.root / "etc/uhyliant" / n).read_text() for n in ("wg.conf", "wg.peers", "station_keys")}

    def now_kept(self):
        return {n: (self.root / "etc/uhyliant" / n).read_text() for n in ("wg.conf", "wg.peers", "station_keys")}

    def test_apply_writes_everything_at_once_and_keeps_it_when_its_station_comes(self):
        before = self.before_apply()
        self.meet.words = {"ab" * 16}
        done = self.run_uhwg("apply", stdin=self.written(f"word={'ab' * 16}\n"), clock=100)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertNotEqual(self.now_kept(), before)
        self.assertEqual(self.peers_now(), {ST1: ("10.64.0.5/32", "198.51.100.7:51850"), ST3: ("10.64.0.7/32", "-")})
        self.assertIn("address=10.72.0.9/32", self.now_kept()["wg.conf"])
        auth = (self.root / "etc/dropbear/authorized_keys").read_text()
        self.assertEqual(auth, f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAthree uh-{N3}\n")
        self.assertIn("pending=yes", self.run_uhwg("status", clock=100).stdout)
        # the camera says the cloud's word in its next look: its entry in the group is bound to this very camera
        self.run_uhwg("watch-turn", clock=101)
        self.assertEqual(self.meet.looks[-1][1]["word"], "ab" * 16)
        self.assertFalse((self.root / "etc/uhyliant/meet.word").exists(), "one use")
        # its station is here through its own tunnel: kept
        self.put("at_198.51.100.7:51850", "")
        self.run_uhwg("watch-turn", clock=103)
        self.assertIn("pending=no", self.run_uhwg("status", clock=103).stdout)
        kept = self.now_kept()
        for t in (230, 400):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.now_kept(), kept)
        self.assertEqual(list((self.root / "etc/uhyliant").glob("wg.prev*")), [])

    def test_what_was_written_comes_back_when_its_station_does_not_come_in_120_s(self):
        before = self.before_apply()
        self.assertEqual(self.run_uhwg("apply", stdin=self.written(), clock=100).returncode, 0)
        for t in (101, 160, 219):
            self.run_uhwg("watch-turn", clock=t)
        self.assertNotEqual(self.now_kept(), before)
        self.run_uhwg("watch-turn", clock=220)
        self.assertEqual(self.now_kept(), before, "a camera is never cut off by what was written to it")
        self.assertEqual(self.peers_now(), {ST1: ("10.48.0.2/32", "-")})
        self.assertEqual((self.root / "etc/dropbear/authorized_keys").read_text(), f"ssh-ed25519 AAAAone uh-{N1}\n")
        self.assertIn("pending=no", self.run_uhwg("status", clock=220).stdout)

    def test_armed_inside_the_wait_the_return_waits_for_disarming(self):
        before = self.before_apply()
        self.run_uhwg("apply", stdin=self.written(), clock=100)
        for t in (220, 240, 300):
            self.station_note(N3, 1, t)
            self.run_uhwg("watch-turn", clock=t)
            self.assertNotEqual(self.now_kept(), before, t)
        self.station_note(N3, 0, 320)
        self.run_uhwg("watch-turn", clock=320)
        self.assertEqual(self.now_kept(), before)

    def test_a_restart_before_its_station_came_waits_again_and_takes_nothing_back_while_it_starts(self):
        before = self.before_apply()
        self.run_uhwg("apply", stdin=self.written(), clock=100)
        self.put("boot_id", "boot-2")
        self.run_uhwg("boot", clock=3)
        self.assertNotEqual(self.now_kept(), before, "a camera that starts may be in the air: as it was written")
        for t in (4, 60, 122):
            self.run_uhwg("watch-turn", clock=t)
        self.assertNotEqual(self.now_kept(), before)
        self.run_uhwg("watch-turn", clock=123)
        self.assertEqual(self.now_kept(), before, "its station did not come in this boot either")

    def test_a_restart_in_flight_takes_nothing_back(self):
        before = self.before_apply()
        self.run_uhwg("apply", stdin=self.written(), clock=100)
        (self.root / "etc/uhyliant/flying").write_text("")
        self.put("boot_id", "boot-2")
        self.run_uhwg("boot", clock=3)
        for t in (4, 123, 300, 500):
            self.run_uhwg("watch-turn", clock=t)
        self.assertNotEqual(self.now_kept(), before)
        self.assertIn("pending=yes", self.run_uhwg("status", clock=500).stdout)

    def test_nothing_is_taken_back_while_a_station_that_cannot_tell_is_connected(self):
        """«Armed» cannot be asked on this drone and somebody is connected: it may be flying (take-off inside the wait)."""
        before = self.before_apply()
        self.run_uhwg("apply", stdin=self.written(), clock=100)
        for t in (219, 221, 260, 300):
            self.station_note(N3, "u", t)
            self.run_uhwg("watch-turn", clock=t)
            self.assertNotEqual(self.now_kept(), before, t)
        self.run_uhwg("watch-turn", clock=400)  # nobody is connected any more
        self.assertEqual(self.now_kept(), before)

    def test_a_station_that_comes_through_the_hub_keeps_what_it_wrote_by_saying_so(self):
        self.before_apply()
        self.run_uhwg("apply", stdin=self.written(by=N3), clock=100)
        self.assertEqual(self.run_uhwg("kept", N1, clock=101).returncode, 2, "only the writer")
        self.assertIn("pending=yes", self.run_uhwg("status", clock=101).stdout)
        self.assertEqual(self.run_uhwg("kept", N3, clock=102).returncode, 0)
        self.assertIn("pending=no", self.run_uhwg("status", clock=102).stdout)
        kept = self.now_kept()
        for t in (230, 400):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.now_kept(), kept)
        self.assertEqual(self.run_uhwg("kept", N3, clock=401).returncode, 0, "nothing waits: fine")

    def test_an_unchanged_link_is_kept_by_its_writers_packets_not_by_the_next_handshake(self):
        """The same config written again (only the list changed): the tunnel is not made anew, so no handshake comes
        for up to two minutes; the writer's bytes after the writing say it is here."""
        self.before_apply()
        self.run_uhwg("apply", stdin=self.written(), clock=100)
        self.run_uhwg("kept", N1, clock=101)
        self.station_rx(**{ST1: 500})
        calls = self.root / "wgstate/eplog"
        self.run_uhwg("apply", stdin=self.written(f"peer={ST2} 10.64.0.6/32 {ST2_ID} -\n"), clock=200)
        self.assertIn("pending=yes", self.run_uhwg("status", clock=200).stdout)
        self.run_uhwg("watch-turn", clock=201)
        self.assertIn("pending=yes", self.run_uhwg("status", clock=201).stdout, "no new byte yet")
        self.station_rx(**{ST1: 600})
        self.run_uhwg("watch-turn", clock=202)
        self.assertIn("pending=no", self.run_uhwg("status", clock=202).stdout)
        self.assertEqual(set(self.peers_now()), {ST1, ST2, ST3})

    def test_apply_refuses_what_would_cut_its_own_writer_off_and_anything_while_armed(self):
        before = self.before_apply()
        cases = (
            self.written(by=N2),  # the writer's tunnel end is not in the list
            self.written(by="x"),
            self.written().replace(f"sshkey=ssh-ed25519 AAAAone uh-{N1}\n", ""),  # keys given, the writer's own missing
            self.written("sshkey=command=\"x\" ssh-ed25519 AAAA uh-x\n"),
            self.written("word=short\n"),
            self.written().replace("address=10.72.0.9/32\n", "address=nonsense\n"),
            self.written(f"peer={ST1} 10.64.0.9/32 - -\n"),  # a key twice
        )
        for text in cases:
            self.assertEqual(self.run_uhwg("apply", stdin=text, clock=100).returncode, 2, text[-80:])
        self.note(1, 100)
        self.assertEqual(self.run_uhwg("apply", stdin=self.written(), clock=100).returncode, 3)
        self.fc(1, 200)
        self.note(0, 200)
        self.assertEqual(self.run_uhwg("apply", stdin=self.written(), clock=200).returncode, 3, "the flight controller's word")
        self.assertEqual(self.now_kept(), before)
        self.assertIn("pending=no", self.run_uhwg("status", clock=200).stdout)
        # no SSH keys given: the keys stay as they are
        self.assertEqual(self.run_uhwg("apply", stdin=self.written(keys=False), clock=300).returncode, 0)
        self.assertEqual(self.now_kept()["station_keys"], before["station_keys"])

    # --- a firmware update runs (uhupgrade's lock): what is written meanwhile may be gone after the restart ------------
    def update_runs(self, runs=True, pid=None):
        lock = self.root / "tmp/uhupgrade.lock"
        shutil.rmtree(lock, True)
        if runs:
            lock.mkdir(parents=True)
            (lock / "pid").write_text(f"{pid or os.getpid()}\n")

    def test_every_change_of_a_station_waits_for_a_firmware_update(self):
        before = self.before_apply()
        other = self.config().replace("192.0.2.1", "192.0.2.99")
        changes = (
            (("set",), other),
            (("restart",), ""),
            (("peer", "add", ST2, "10.48.0.3/32"), ""),
            (("peer", "del", ST1), ""),
            (("peer", "set"), ""),
            (("token", "set"), "p" * 40),
            (("token", "clear"), ""),
            (("apply",), self.written()),
        )
        self.update_runs()
        for args, stdin in changes:
            done = self.run_uhwg(*args, stdin=stdin, clock=100)
            self.assertEqual(done.returncode, 5, args)
            self.assertIn("busy", done.stderr)
        # «Втрачено» as well: it does not say «cleared» about what the restart may bring back
        files = ("etc/uhyliant/wg.conf", "etc/uhyliant/wg.peers")
        kept = [(self.root / name).read_text() for name in files]
        self.assertEqual(self.run_uhwg("clear", clock=100).returncode, 5)
        self.assertEqual([(self.root / name).read_text() for name in files], kept)
        self.assertEqual(self.now_kept(), before)
        self.assertEqual(self.run_uhwg("token", "hash").stdout.strip(), "none")
        self.assertTrue((self.root / "sys/class/net/wg0").exists(), "the link the update may come over stays")
        self.assertIn("pending=no", self.run_uhwg("status", clock=100).stdout)
        self.assertEqual([p.name for p in (self.root / "var/run").glob("uhwg.apply*")], [], "no keys are left lying about")
        # armed goes first: the station then says «after landing», which is true
        self.note(1, 100)
        self.assertEqual(self.run_uhwg("apply", stdin=self.written(), clock=100).returncode, 3)
        self.note(0, 100)
        # the lock of an update that has died counts for nothing
        gone = subprocess.Popen(["true"])
        gone.wait()
        self.update_runs(pid=gone.pid)
        self.assertEqual(self.run_uhwg("apply", stdin=self.written(), clock=100).returncode, 0)
        self.assertNotEqual(self.now_kept(), before)

    def test_nobody_is_taken_away_while_a_firmware_update_runs(self):
        self.direct()
        keys = self.root / "etc/uhyliant/station_keys"
        text = f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAtwo uh-{N2}\nssh-ed25519 AAAAold\n"
        keys.write_text(text)
        self.put("etc/uhyliant/box.bound", "")
        self.meet.gone, self.meet.whole = {N1}, True
        self.update_runs()
        self.fc(0, 100)
        self.run_uhwg("look", clock=100)
        self.assertTrue(self.meet.looks[-1][1]["fly"], "what it holds is said, nobody is asked to go")
        self.assertEqual((set(self.peers_now()), keys.read_text()), ({ST1, ST2}, text))
        # over (refused, or this is after the restart): asked again within seconds, not in two minutes
        self.update_runs(False)
        self.fc(0, 111)
        self.run_uhwg("watch-turn", clock=111)
        self.assertEqual(set(self.peers_now()), {ST2})
        self.assertEqual(keys.read_text(), f"ssh-ed25519 AAAAtwo uh-{N2}\n")

    def test_an_update_that_began_while_the_cloud_was_answering(self):
        self.direct()
        keys = self.root / "etc/uhyliant/station_keys"
        text = f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAtwo uh-{N2}\nssh-ed25519 AAAAold\n"
        keys.write_text(text)
        self.put("etc/uhyliant/box.bound", "")
        self.meet.gone, self.meet.whole = {N1}, True
        lock = self.root / "tmp/uhupgrade.lock"
        (self.bin / "curl").write_text(
            f'#!/bin/sh\n"{shutil.which("curl")}" "$@"\nr=$?\nmkdir -p "{lock}"\necho {os.getpid()} >"{lock}/pid"\nexit $r\n'
        )
        (self.bin / "curl").chmod(0o755)
        self.fc(0, 100)
        self.run_uhwg("look", clock=100)
        self.assertNotIn("fly", self.meet.looks[-1][1])
        self.assertEqual((set(self.peers_now()), keys.read_text()), ({ST1, ST2}, text))

    def test_what_a_station_wrote_is_not_taken_back_while_a_firmware_update_runs(self):
        before = self.before_apply()
        self.assertEqual(self.run_uhwg("apply", stdin=self.written(), clock=100).returncode, 0)
        self.update_runs()
        self.run_uhwg("watch-turn", clock=230)
        self.assertNotEqual(self.now_kept(), before)
        self.update_runs(False)
        self.run_uhwg("watch-turn", clock=231)
        self.assertEqual(self.now_kept(), before)

    # --- the group's server and ONE member PC; what the camera says it holds ------------------------------------------
    def one_station(self, hub=True):
        self.direct(peers=f"peer={ST1} 10.64.0.5/32 {ST1_ID} -\n", hub=hub)
        (self.root / "etc/uhyliant/station_keys").write_text(f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAhub uh-{HN}\n")
        self.run_uhwg("up", clock=100)

    def said(self):
        return [b for _, b in self.meet.looks if "have" in b]

    def test_the_only_station_goes_while_the_groups_server_stays(self):
        """The owner's own set-up: the group's server PC and one member PC. The server is the hub's end here."""
        self.one_station()
        self.put("etc/uhyliant/box.bound", "")
        self.meet.gone = {N1}
        self.fc(0, 100)
        self.run_uhwg("look", clock=100)
        self.assertEqual(sorted(self.said()[-1]["have"]), sorted([HN, N1]))
        self.assertEqual(self.peers_now(), {})
        self.assertEqual((self.root / "etc/dropbear/authorized_keys").read_text(), f"ssh-ed25519 AAAAhub uh-{HN}\n")
        self.assertEqual(self.state("endpoint"), "192.0.2.1:51847", "the server's end is as it was")
        self.assertIn("peers=0\n", self.run_uhwg("status", clock=100).stdout)
        # it looks again at once, and goes on saying what it holds with no station left on it
        self.fc(0, 101)
        self.run_uhwg("watch-turn", clock=101)
        self.assertEqual([self.said()[-1][k] for k in ("have", "keys", "old")], [[HN], [HN], 0])
        asked = len(self.said())
        for t in range(102, 230):
            self.fc(0, t)
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(len(self.said()), asked + 1, "every 2 min")
        self.assertLessEqual(len(self.meet.looks), asked + 3, "and nothing else is asked: nobody's letters to read")

    def test_a_camera_of_no_group_with_no_station_asks_nothing(self):
        self.run_uhwg("set", stdin=self.config())
        self.run_uhwg("up", clock=100)
        for t in range(100, 140):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.meet.looks, [])

    def test_the_only_station_never_goes_without_a_server(self):
        self.one_station(hub=False)
        self.meet.gone = {N1}
        self.run_uhwg("look", clock=100)
        self.assertEqual(self.said()[-1]["have"], [N1])
        self.assertEqual(set(self.peers_now()), {ST1})
        # … nor when a faulty cloud asks for it, nor the server together with the last station
        self.meet.force_gone = [N1]
        self.run_uhwg("look", clock=300)
        self.assertEqual(set(self.peers_now()), {ST1})
        self.assertIn(f"uh-{N1}", (self.root / "etc/uhyliant/station_keys").read_text())

    def test_a_faulty_cloud_cannot_take_the_server_and_the_last_station(self):
        self.one_station()
        self.meet.force_gone = sorted([HN, N1])
        self.fc(0, 100)
        self.run_uhwg("look", clock=100)
        self.assertEqual(set(self.peers_now()), {ST1})
        self.assertEqual((self.root / "etc/uhyliant/station_keys").read_text().count("uh-"), 2)

    def test_a_key_left_without_its_tunnel_end_is_said_and_taken_away(self):
        """The tunnel end went, the SSH key did not (no room at that moment): it is not «gone» until it is."""
        self.direct()
        keys = self.root / "etc/uhyliant/station_keys"
        keys.write_text(f"ssh-ed25519 AAAAtwo uh-{N2}\nssh-ed25519 AAAAthree uh-{N3}\nssh-ed25519 AAAAold stationkey\n")
        self.run_uhwg("up", clock=100)
        self.fc(0, 100)
        self.run_uhwg("look", clock=100)
        self.assertEqual(sorted(self.said()[-1]["keys"]), sorted([N2, N3]))
        self.assertEqual(self.said()[-1]["old"], 1, "a key with no name: nobody can tell whose")
        self.assertEqual(set(self.peers_now()), {ST1, ST2})
        self.meet.gone = {N3}
        self.fc(0, 300)
        self.run_uhwg("look", clock=300)
        self.assertNotIn(f"uh-{N3}", (self.root / "etc/dropbear/authorized_keys").read_text())
        self.assertEqual(set(self.peers_now()), {ST1, ST2})
        self.fc(0, 301)
        self.run_uhwg("watch-turn", clock=301)
        self.assertEqual(self.said()[-1]["keys"], [N2])

    def test_taken_off_in_flight_said_at_once_gone_soon_after_the_landing(self):
        self.one_station()
        self.meet.gone = {N1}
        self.fc(1, 100)
        self.run_uhwg("watch-turn", clock=100)
        for t in range(101, 400):
            self.fc(1, t)
            self.run_uhwg("watch-turn", clock=t)
        said = self.said()
        self.assertEqual({b.get("fly") for b in said}, {True})
        self.assertIn(len(said), (3, 4), "every 2 min in flight")
        self.assertEqual(set(self.peers_now()), {ST1})
        for t in range(400, 416):
            self.fc(0, t)
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.peers_now(), {}, "within seconds of the landing")
        self.assertNotIn("fly", self.said()[-1])

    def test_the_clouds_ask_now_is_answered_within_one_look_on_the_ground(self):
        """A station is taken out of the group while it is connected: the cloud marks the camera's mailbox, the camera
        looks into it every 10 s on the ground and asks who goes at once."""
        self.one_station()
        self.put("etc/uhyliant/box.bound", "")
        rx = 1000
        for t in range(100, 400):
            rx += 100
            self.station_rx(**{ST1: rx})
            self.fc(0, t)
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(set(self.peers_now()), {ST1})
        looks = len(self.meet.looks)
        self.assertGreaterEqual(looks, 25, "every 10 s while a station is connected, on the ground")
        self.meet.gone, self.meet.ask = {N1}, True
        gone_at = None
        for t in range(400, 430):
            rx += 100
            self.station_rx(**{ST1: rx})
            self.fc(0, t)
            self.run_uhwg("watch-turn", clock=t)
            if gone_at is None and not self.peers_now():
                gone_at = t
        self.assertIsNotNone(gone_at)
        self.assertLessEqual(gone_at - 400, 16, "one look to hear it, the next one to ask")
        self.assertFalse(self.meet.ask)

    def test_in_flight_the_mailbox_keeps_its_calm_pace_and_ask_now_takes_nobody(self):
        self.one_station()
        self.put("etc/uhyliant/box.bound", "")
        self.meet.gone, self.meet.ask = {N1}, True
        rx = 1000
        for t in range(100, 400):
            rx += 100
            self.station_rx(**{ST1: rx})
            self.fc(1, t)
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(set(self.peers_now()), {ST1})
        self.assertLessEqual(len(self.meet.looks), 12, "every 60 s, and what it holds every 2 min")
        self.assertTrue(all(b.get("fly") for b in self.said()))

    def test_keys_with_no_name_go_from_a_camera_of_a_cloud_group_once_it_has_named_ones(self):
        self.one_station()
        keys = self.root / "etc/uhyliant/station_keys"
        named = f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAhub uh-{HN}\n"
        keys.write_text(named + "ssh-ed25519 AAAAold stationkey\nssh-ed25519 AAAAbare\n")
        # not a cloud group's camera: untouched
        self.fc(0, 100)
        self.run_uhwg("look", clock=100)
        self.assertIn("AAAAold", keys.read_text())
        # armed: untouched
        self.put("etc/uhyliant/box.bound", "")
        self.fc(1, 300)
        self.run_uhwg("look", clock=300)
        self.assertIn("AAAAold", keys.read_text())
        # on the ground, but the cloud has not said the list is whole (a PC of the group is not updated yet, or its
        # named key is not on this camera): a key with no name may be that PC's only way in. Untouched.
        self.fc(0, 400)
        self.run_uhwg("look", clock=400)
        self.assertIn("AAAAold", keys.read_text())
        self.assertIn("AAAAbare", keys.read_text())
        self.meet.whole = True
        self.fc(1, 450)
        self.run_uhwg("look", clock=450)
        self.assertIn("AAAAold", keys.read_text(), "armed: untouched, whatever the cloud says")
        self.fc(0, 500)
        self.run_uhwg("look", clock=500)
        self.assertEqual(keys.read_text(), named)
        self.assertEqual((self.root / "etc/dropbear/authorized_keys").read_text(), named)
        self.assertEqual(set(self.peers_now()), {ST1}, "nobody was taken away")
        self.fc(0, 501)
        self.run_uhwg("watch-turn", clock=501)
        # only keys with no name: they stay (the camera's last way in), and are still said
        keys.write_text("ssh-ed25519 AAAAold stationkey\n")
        self.run_uhwg("look", clock=700)
        self.assertEqual(keys.read_text(), "ssh-ed25519 AAAAold stationkey\n")

    def test_a_station_taken_away_while_the_list_is_not_whole_leaves_the_unnamed_keys(self):
        self.direct()
        keys = self.root / "etc/uhyliant/station_keys"
        keys.write_text(f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAtwo uh-{N2}\nssh-ed25519 AAAAold\n")
        self.put("etc/uhyliant/box.bound", "")
        self.meet.gone = {N1}
        self.fc(0, 100)
        self.run_uhwg("look", clock=100)
        self.assertEqual(set(self.peers_now()), {ST2})
        self.assertEqual(keys.read_text(), f"ssh-ed25519 AAAAtwo uh-{N2}\nssh-ed25519 AAAAold\n")

    def test_the_last_key_that_may_log_in_is_never_removed(self):
        """Two PCs of one account once shared one key, written under one of them: taking that PC out of the group
        would have left the camera with no login at all (there is no password here)."""
        self.direct()
        keys = self.root / "etc/uhyliant/station_keys"
        keys.write_text(f"ssh-ed25519 AAAAone uh-{N1}\n")
        auth = self.root / "etc/dropbear/authorized_keys"
        auth.parent.mkdir(parents=True, exist_ok=True)
        auth.write_text(f"ssh-ed25519 AAAAone uh-{N1}\n")
        self.meet.gone = {N1}
        self.fc(0, 100)
        self.run_uhwg("look", clock=100)
        self.assertEqual(set(self.peers_now()), {ST2}, "its tunnel end is gone")
        self.assertEqual(keys.read_text(), f"ssh-ed25519 AAAAone uh-{N1}\n", "the key stays: the only way in")
        self.assertEqual(auth.read_text(), f"ssh-ed25519 AAAAone uh-{N1}\n")
        # … and the camera goes on saying it holds it: no «доступ забрано ✓» for that station
        self.fc(0, 101)
        self.run_uhwg("watch-turn", clock=101)
        self.assertEqual(self.meet.looks[-1][1]["keys"], [N1])
        # another key is there: now it goes
        keys.write_text(f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAtwo uh-{N2}\n")
        self.fc(0, 300)
        self.run_uhwg("look", clock=300)
        self.assertEqual(keys.read_text(), f"ssh-ed25519 AAAAtwo uh-{N2}\n")
        self.assertEqual(auth.read_text(), f"ssh-ed25519 AAAAtwo uh-{N2}\n")

    def test_an_answer_that_did_not_come_is_asked_for_again_in_seconds_not_in_two_minutes(self):
        self.direct()
        (self.root / "etc/uhyliant/station_keys").write_text(f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAtwo uh-{N2}\n")
        for t in range(100, 130):  # the first answer: the calm pace begins
            self.fc(0, t)
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(set(self.peers_now()), {ST1, ST2})
        self.meet.gone, self.meet.ask, self.meet.silent = {N1}, True, False
        gone_at = None
        for t in range(130, 200):
            self.meet.silent = 133 <= t < 150  # the cloud is down just when the camera says what it holds
            self.fc(0, t)
            self.station_rx(**{ST2: 5000 + t})
            self.put("rx", str(t))
            self.run_uhwg("watch-turn", clock=t)
            if gone_at is None and set(self.peers_now()) == {ST2}:
                gone_at = t
        self.assertIsNotNone(gone_at)
        self.assertLessEqual(gone_at, 150 + 12, "asked again some seconds after the cloud is back")

    def test_what_may_log_in_is_made_anew_also_when_no_key_is_left_to_drop(self):
        """A power cut between the two files: the list of keys was cut already, what may log in was not."""
        root = self.root
        (root / "etc/uhyliant").mkdir(parents=True, exist_ok=True)
        (root / "etc/dropbear").mkdir(parents=True, exist_ok=True)
        (root / "etc/uhyliant/station_keys").write_text(f"ssh-ed25519 AAAAone uh-{N1}\n")
        (root / "etc/dropbear/authorized_keys").write_text(f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAold\n")
        env = dict(os.environ, UH_ROOT=str(root), PATH=f"{self.bin}{os.pathsep}{os.environ['PATH']}")
        done = subprocess.run([*os.environ.get("UHWG_SH", "sh").split(), str(UHKEYS), "named"], env=env, capture_output=True, text=True)
        self.assertEqual(done.returncode, 0, "one went now: its open sessions are closed too")
        self.assertEqual((root / "etc/dropbear/authorized_keys").read_text(), f"ssh-ed25519 AAAAone uh-{N1}\n")

    def test_the_cloud_taking_the_camera_is_kept_and_forgotten_with_the_group(self):
        self.one_station()
        self.meet.words = {"ab" * 16}
        self.put("etc/uhyliant/meet.word", "ab" * 16)
        self.assertIn("bound=no\n", self.run_uhwg("status", clock=100).stdout)
        self.run_uhwg("look", clock=100)
        self.assertIn("bound=yes\n", self.run_uhwg("status", clock=100).stdout)
        self.run_uhwg("clear", clock=100)
        self.assertIn("bound=no\n", self.run_uhwg("status", clock=100).stdout)

    def test_a_list_that_only_adds_the_direct_address_keeps_the_running_link(self):
        """The first list a station writes through the group's server: the link it came over is not made anew."""
        self.before_apply()
        dels = self.root / "linkdel.log"
        dels.unlink(missing_ok=True)
        (self.root / "addresses.log").unlink(missing_ok=True)
        hub_key = f"sshkey=ssh-ed25519 AAAAhub uh-{HN}\n"
        done = self.run_uhwg("apply", stdin=self.written(hub_key, by=HN), clock=100)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertFalse(dels.exists(), "the link was never taken down")
        self.assertEqual((self.root / "addresses.log").read_text().split(), ["10.72.0.9/32"])
        self.assertEqual(self.peers_now(), {ST1: ("10.64.0.5/32", "198.51.100.7:51850"), ST3: ("10.64.0.7/32", "-")})
        self.assertEqual(self.state("endpoint"), "192.0.2.1:51847")
        self.assertIn("address=10.72.0.9/32", self.now_kept()["wg.conf"])
        # its writer says «kept» through that same link
        self.assertEqual(self.run_uhwg("kept", HN, clock=105).returncode, 0)
        self.assertIn("pending=no", self.run_uhwg("status", clock=105).stdout)
        # the same list again changes nothing; another server (its key) does make the link anew
        self.assertEqual(self.run_uhwg("apply", stdin=self.written(hub_key, by=HN), clock=110).returncode, 0)
        self.assertFalse(dels.exists())
        other = self.written(by=N1).replace(HUB_KEY, "J" * 43 + "=")
        self.assertEqual(self.run_uhwg("apply", stdin=other, clock=120).returncode, 0)
        self.assertTrue(dels.exists())

    def test_an_empty_station_list_is_taken_from_the_groups_server(self):
        self.before_apply()
        text = self.config() + f"address=10.72.0.9/32\nsshkey=ssh-ed25519 AAAAhub uh-{HN}\nby={HN}\n"
        self.assertEqual(self.run_uhwg("apply", stdin=text, clock=100).returncode, 0)
        self.assertEqual(self.peers_now(), {})
        self.assertEqual((self.root / "etc/dropbear/authorized_keys").read_text(), f"ssh-ed25519 AAAAhub uh-{HN}\n")
        self.assertEqual(self.run_uhwg("kept", HN, clock=101).returncode, 0)

    def test_after_somebody_was_taken_away_the_next_word_comes_with_a_new_secret(self):
        self.direct()
        self.meet.gone = {N2}
        self.run_uhwg("look", clock=100)
        self.assertEqual(set(self.peers_now()), {ST1})
        old = self.box_id()
        text = self.config() + f"address=10.72.0.9/32\npeer={ST1} 10.64.0.5/32 {ST1_ID} -\nby={N1}\n"
        self.assertEqual(self.run_uhwg("apply", stdin=text, clock=110).returncode, 0)
        self.assertEqual(self.box_id(), old, "no word: the cloud could not learn a new id")
        self.assertEqual(self.run_uhwg("apply", stdin=text + f"word={'cd' * 16}\n", clock=120).returncode, 0)
        self.run_uhwg("watch-turn", clock=121)
        self.assertNotEqual(self.box_id(), old)
        self.assertEqual(self.meet.looks[-1][0], self.box_id())
        self.assertIn("renew=no", self.run_uhwg("status", clock=121).stdout)

    def test_everybody_silent_with_no_gateway_asks_dhcp_again_without_a_hub(self):
        self.cable()
        self.put("route", "192.168.1.0/24 dev eth0 scope link\ndefault via 192.168.1.1 dev eth0")  # does not answer
        self.direct(hub=False)
        for t in range(100, 131):
            self.run_uhwg("watch-turn", clock=t)
        self.assertEqual(self.got(["USR2", "USR1"]), ["USR2", "USR1"], "nobody there for 30 s and no gateway")

    def test_a_stalled_dhcp_client_still_shows_the_order_of_the_signals(self):
        """The test's own stand-in: it did not run for 2 s while both signals were sent (a loaded PC)."""
        self.cable()
        self.put("route", "192.168.1.0/24 dev eth0 scope link\ndefault via 192.168.1.1 dev eth0")  # does not answer
        self.direct(hub=False)
        for t in range(100, 130):
            self.run_uhwg("watch-turn", clock=t)
        pid = int((self.root / "var/run/udhcpc.eth0.pid").read_text())
        os.kill(pid, signal.SIGSTOP)
        wakes = threading.Timer(2.5, os.kill, (pid, signal.SIGCONT))
        wakes.start()
        self.addCleanup(wakes.join)
        self.run_uhwg("watch-turn", clock=130)
        wakes.join()
        self.assertEqual(self.got(["USR2", "USR1"]), ["USR2", "USR1"])

    def key_file(self, name, node, at, station="0a1b2c3d4e5f"):
        """A station's control key for the agent, as a station writes it (camera_agent_wire.join_command); at: its time."""
        path = self.root / "tmp/uhagent.keys" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f"id={station}\nkey={'5' * 32}\nname=PC\nstart=1\nnode={node}\n")
        os.utime(path, (at, at))
        return path

    def test_who_is_taken_away_leaves_no_unread_key_for_the_agent(self):
        """No agent runs, so the key files wait. Their times say nothing: the camera's clock may have been set back since."""
        self.direct()
        keys = self.root / "etc/uhyliant/station_keys"
        keys.write_text(f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAtwo uh-{N2}\n")
        soon = time.time() + 86400  # written before the clock went back: «newer» than everything that comes
        by_node = self.key_file("0a1b2c3d4e5f", N1, soon)
        half = self.key_file("0a1b2c3d4e5f.tmp", N1, soon)
        by_id = self.key_file(N1, "", soon, station=N1)
        other = self.key_file("1a1b2c3d4e5f", N2, soon, station="1a1b2c3d4e5f")
        like = self.key_file("2a1b2c3d4e5f", N1[:-1], soon, station=N1 + "0")
        self.meet.gone = {N1}
        self.station_note(N2, 0, 100)
        self.fc(0, 100)
        self.run_uhwg("look", clock=100)
        self.assertEqual(set(self.peers_now()), {ST2})
        self.assertEqual([p.exists() for p in (by_node, half, by_id)], [False] * 3, "its own keys are gone")
        self.assertTrue(other.exists() and like.exists(), "nobody else's")
        self.assertTrue((self.root / f"tmp/uhagent.keys/gone-{N1}").exists())

    def test_who_is_let_in_again_is_not_forgotten_by_an_older_word(self):
        """«gone=» still unread when its station is let in: it goes, by whatever way it is let in, and only its own."""
        gone = {n: self.root / f"tmp/uhagent.keys/gone-{n}" for n in (N1, N2, N3, HN)}

        def words():
            for n, path in gone.items():
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(f"gone={n}\n")

        def left():
            return {n for n, path in gone.items() if path.exists()}

        words()
        self.assertEqual(self.run_uhwg("set", stdin=self.config()).returncode, 0)
        self.assertEqual(left(), {N1, N2, N3}, "set: the group's server")
        words()
        self.assertEqual(self.run_uhwg("peer", "add", ST1, "10.48.0.2/32", clock=100).returncode, 0)
        self.assertEqual(left(), {N2, N3, HN}, "peer add")
        words()
        whole = f"peer={ST1} 10.48.0.2/32 - -\npeer={ST2} 10.48.0.3/32 - -\n"
        self.assertEqual(self.run_uhwg("peer", "set", stdin=whole, clock=100).returncode, 0)
        self.assertEqual(left(), {N3, HN}, "peer set")
        words()
        self.assertEqual(self.run_uhwg("peer", "del", ST2, clock=100).returncode, 0)
        self.assertEqual(left(), set(gone), "peer del lets nobody in")
        self.assertEqual(self.run_uhwg("apply", stdin=self.written(keys=False), clock=100).returncode, 0)
        self.assertEqual(left(), {N2}, "apply: its stations and the group's server")

        # an SSH key alone (a station that comes through the group's server, or no tunnel at all)
        def uhkeys(*args):
            env = dict(os.environ, UH_ROOT=str(self.root), UHU_LOCK=str(self.root / "tmp/uhupgrade.lock"))
            env["PATH"] = f"{self.bin}{os.pathsep}{env['PATH']}"
            done = subprocess.run([*os.environ.get("UHWG_SH", "sh").split(), str(UHKEYS), *args], capture_output=True, text=True, env=env, timeout=60)
            self.assertEqual(done.returncode, 0, done.stderr)

        uhkeys("add", f"ssh-ed25519 AAAAone uh-{N1}")
        words()
        uhkeys("add", f"ssh-ed25519 AAAAtwo uh-{N2}")
        self.assertEqual(left(), {N1, N3, HN}, "uhkeys add: the one whose key came")
        words()
        (self.root / "etc/uhyliant/station_keys").write_text(f"ssh-ed25519 AAAAone uh-{N1}\nssh-ed25519 AAAAthree uh-{N3}\n")
        uhkeys("apply")
        self.assertEqual(left(), {N1, N2, HN}, "uhkeys apply")
        uhkeys("remove", f"uh-{N1}")
        self.assertEqual(left(), {N1, N2, HN}, "a removal lets nobody in")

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
