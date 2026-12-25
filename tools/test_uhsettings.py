"""The camera's own settings survive a power cut and a full settings partition: S01uhforget (/etc/waybeam.json),
uhkeys, S02uhfirstboot and the shared uh.sh. The real scripts over a folder standing in for / (UH_ROOT)."""

from __future__ import annotations

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import unittest
import unittest.mock
from pathlib import Path

OVERLAY = Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay"
os.environ["UH_LIB"] = str(OVERLAY / "usr/share/uhyliant/uh.sh")
SHELL = os.environ.get("UHWG_SH", "sh").split()

# Waybeam's json_cli as it is: the real file opened with "wb" (emptied), then written; no temporary file.
JSON_CLI = """
import json, os, sys
a = sys.argv[1:]
opt = {"-i": None, "-o": None}
mode = key = value = None
while a:
    x = a.pop(0)
    if x == "-g": mode, key = "g", a.pop(0)
    elif x == "-s": mode, key, value = "s", a.pop(0), a.pop(0)
    else: opt[x] = a.pop(0)
try: data = json.load(open(opt["-i"]))
except Exception: sys.exit("bad input")
*path, last = key.strip(".").split(".")
node = data
for p in path: node = node.get(p, {})
if mode == "g":
    if last not in node: sys.exit("Key not found")
    print(node[last]); sys.exit(0)
node[last] = json.loads(value)
text = json.dumps(data, indent=2) + "\\n"
f = open(opt["-o"] or opt["-i"], "w"); f.flush()
if os.environ.get("CUT_JSON"): os.killpg(0, 9)
f.write(text); f.close()
"""
KEY1 = "ssh-ed25519 " + "A" * 60 + " station-1"
KEY2 = "ssh-ed25519 " + "B" * 60 + " station-2"
KEY3 = "ssh-ed25519 " + "C" * 60 + " station-3"
WG_CONF = (
    "address=10.47.1.5/16;allowed=10.47.0.0/24;hub_key=" + "H" * 43 + "=;endpoint=192.0.2.1:51847;keepalive=15"
)


@unittest.skipUnless(shutil.which("sh") and Path("/dev/full").exists(), "needs sh and /dev/full")
class Base(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="uhset-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        for sub in ("bin", "etc/uhyliant", "etc/dropbear", "rom/etc", "tmp", "env", "var/run",
                    "usr/lib", "usr/share/uhyliant"):
            (self.root / sub).mkdir(parents=True)
        (self.root / "json_cli.py").write_text(JSON_CLI)
        stand = {
            "json_cli": f'exec "{sys.executable}" "$UH_ROOT/json_cli.py" "$@"\n',
            "logger": 'echo "logger $*" >>"$UH_ROOT/calls"\n',
            "mount": 'echo "mount $*" >>"$UH_ROOT/calls"\n',
            "sync": "exit 0\n",
            "fw_printenv": '[ "$1" = -n ] && shift\n[ -f "$UH_ROOT/env/$1" ] || exit 1\ncat "$UH_ROOT/env/$1"\n',
            "fw_setenv": 'if [ -n "$2" ]; then echo "$2" >"$UH_ROOT/env/$1"; else rm -f "$UH_ROOT/env/$1"; fi\n',
            "wg": 'case "$1" in genkey) echo "PRIVATE=";; pubkey) cat >/dev/null; echo "PUBLIC=";; esac\n',
            "uhkeys": f'exec {" ".join(SHELL)} "{OVERLAY / "usr/bin/uhkeys"}" "$@"\n',
            "uhwg": f'UHWG_ROOT=$UH_ROOT exec {" ".join(SHELL)} "{OVERLAY / "usr/bin/uhwg"}" "$@"\n',
        }
        for name, text in stand.items():
            self.stand(name, text)

    def stand(self, name, text):
        path = self.root / "bin" / name
        path.write_text("#!/bin/sh\n" + text, newline="\n")
        path.chmod(0o755)

    def env(self, **more):
        path = f"{self.root / 'bin'}{os.pathsep}{os.environ['PATH']}"
        return dict(os.environ, UH_ROOT=str(self.root), PATH=path, **more)

    def run_it(self, script, *args, stdin="", **more):
        return subprocess.run([*SHELL, str(OVERLAY / script), *args], input=stdin, capture_output=True, text=True,
                              env=self.env(**more), timeout=30, start_new_session=True)

    def calls(self):
        path = self.root / "calls"
        return path.read_text() if path.exists() else ""

    def full(self, rel):
        """No room for this file: every write to «<file>.new» fails with ENOSPC."""
        (self.root / (rel + ".new")).symlink_to("/dev/full")

    def read(self, rel):
        return (self.root / rel).read_text()


class Forget(Base):
    def setUp(self):
        super().setUp()
        self.good = {
            "outgoing": {"enabled": True, "server": "udp://192.0.2.7:5600"},
            "video0": {"size": "1920x1080", "bitrate": 9000},
            "snapshot": {"enabled": False},
        }
        self.rom = {
            "outgoing": {"enabled": False, "server": ""},
            "video0": {"size": "1280x720", "bitrate": 4096},
            "snapshot": {"enabled": True},
        }
        self.cfg = self.root / "etc/waybeam.json"
        self.cfg.write_text(json.dumps(self.good, indent=2) + "\n")
        (self.root / "rom/etc/waybeam.json").write_text(json.dumps(self.rom, indent=2) + "\n")
        (self.root / "usr/lib/os-release").write_text("UHYLIANT_VERSION=2.1.49\n")
        (self.root / "usr/share/uhyliant/waybeam-image.conf").write_text("# keys\n.snapshot.enabled true\n")

    def start(self, **more):
        return self.run_it("etc/init.d/S01uhforget", "start", **more)

    def config(self):
        return json.loads(self.cfg.read_text())

    def test_the_station_is_forgotten_and_the_image_settings_applied_once(self):
        self.start()
        self.assertEqual(self.config()["outgoing"], {"enabled": False, "server": ""})
        self.assertEqual(self.config()["video0"], self.good["video0"], "the camera's own settings stay")
        self.assertTrue(self.config()["snapshot"]["enabled"])
        self.assertEqual(self.read("etc/uhyliant/waybeam-image").strip(), "2.1.49")

    def test_nothing_to_change_is_not_written(self):
        self.start()
        before = self.cfg.stat()
        self.start()
        after = self.cfg.stat()
        self.assertEqual((before.st_ino, before.st_mtime_ns), (after.st_ino, after.st_mtime_ns))

    def test_a_cut_while_json_cli_writes_leaves_the_file_whole(self):
        self.start(CUT_JSON="1")
        self.assertEqual(self.config(), self.good)

    def test_a_power_cut_at_any_command_leaves_a_whole_file(self):
        """The script killed at its n-th command, for every n; then the next boot."""
        real = {n: shutil.which(n) for n in ("mv", "cat", "rm", "mkdir", "sed", "grep")}
        real["json_cli"] = str(self.root / "bin/json_cli.real")
        (self.root / "bin/json_cli").rename(real["json_cli"])
        for name, path in real.items():
            self.stand(name, 'n=$(($(wc -c <"$UH_ROOT/count") + 1))\nprintf x >>"$UH_ROOT/count"\n'
                       f'[ "$n" = "$CUT_AT" ] && kill -9 0\nexec "{path}" "$@"\n')
        cuts = 0
        for n in range(1, 80):
            self.cfg.write_text(json.dumps(self.good, indent=2) + "\n")
            for old in ("etc/uhyliant/waybeam-image", "etc/waybeam.json.new"):
                (self.root / old).unlink(missing_ok=True)
            (self.root / "count").write_text("")
            done = self.start(CUT_AT=str(n))
            config = self.config()  # whole, whatever happened
            self.assertEqual(config["video0"], self.good["video0"], n)
            if done.returncode != -signal.SIGKILL:
                break
            cuts += 1
            (self.root / "count").write_text("")
            self.start(CUT_AT="0")
            self.assertEqual(self.config()["outgoing"], {"enabled": False, "server": ""}, n)
        self.assertGreater(cuts, 5)
        self.assertLess(n, 79, "the script ran to its end without a cut")

    def test_an_empty_cut_or_missing_file_comes_back_from_the_image(self):
        text = json.dumps(self.good, indent=2)
        for broken in ("", text[: len(text) // 2], "\0" * 300, None):
            if broken is None:
                self.cfg.unlink()
            else:
                self.cfg.write_text(broken)
            self.start()
            self.assertEqual(self.config(), self.rom, repr(broken)[:20])

    def test_a_full_partition_never_empties_it(self):
        self.full("etc/waybeam.json")
        self.start()
        self.assertEqual(self.config(), self.good)
        self.assertFalse((self.root / "etc/uhyliant/waybeam-image").exists(), "not done: again at the next boot")

    def test_a_broken_file_and_no_room_still_starts_the_video(self):
        self.cfg.write_text("")
        self.full("etc/waybeam.json")
        self.start()
        self.assertIn("mount --bind", self.calls(), "the image's settings from RAM for this boot")

    def test_every_stations_note_is_forgotten(self):
        for name in ("uh_station", "uh_station.0a1b2c3d"):
            (self.root / "tmp" / name).write_text("at=5\narmed=1\n")
        self.start()
        self.assertEqual(list((self.root / "tmp").glob("uh_station*")), [])


class Keys(Base):
    AUTH, STATION = "etc/dropbear/authorized_keys", "etc/uhyliant/station_keys"

    def keys(self, *args):
        return self.run_it("usr/bin/uhkeys", *args)

    def test_add_remove_list(self):
        self.assertEqual(self.keys("add", KEY1).returncode, 0)
        self.assertEqual(self.keys("add", KEY2).returncode, 0)
        self.assertEqual(self.keys("list").stdout.splitlines(), [KEY1, KEY2])
        self.assertEqual(self.keys("remove", "station-1").returncode, 0)
        self.assertEqual(self.keys("list").stdout.splitlines(), [KEY2])
        # the last way in stays, whoever asks: a camera nobody can log in to needs a programmer
        self.assertEqual(self.keys("remove", "station-2").returncode, 3)
        self.assertEqual(self.keys("list").stdout.splitlines(), [KEY2])
        self.assertNotEqual(self.keys("add", "junk").returncode, 0)

    def test_a_full_partition_keeps_every_key(self):
        self.keys("add", KEY1)
        # a key more in the list than in authorized_keys, so there is something to write
        (self.root / self.STATION).write_text(f"{KEY1}\n{KEY2}\n")
        self.full(self.AUTH)
        self.assertNotEqual(self.keys("apply").returncode, 0, "says that it failed")
        self.assertEqual(self.read(self.AUTH).splitlines(), [KEY1])
        self.full(self.STATION)
        self.assertNotEqual(self.keys("remove", "station-2").returncode, 0)
        self.assertEqual(self.read(self.STATION).splitlines(), [KEY1, KEY2])

    def test_removed_is_said_only_when_it_may_log_in_no_more(self):
        """The list was saved, authorized_keys was not: asked again, it is still «no» until that is written too."""
        self.keys("add", KEY1)
        self.keys("add", KEY2)
        blocked = self.root / (self.AUTH + ".new")
        blocked.mkdir()
        for _ in range(2):
            self.assertEqual(self.keys("remove", "station-1").returncode, 1)
            self.assertIn(KEY1, self.read(self.AUTH))
        blocked.rmdir()
        self.assertEqual(self.keys("remove", "station-1").returncode, 0)
        self.assertEqual(self.read(self.AUTH).splitlines(), [KEY2])
        self.assertEqual(self.keys("remove", "station-1").returncode, 0, "nothing left to do")

    def test_a_key_that_only_the_working_file_holds(self):
        for station in ("", None):
            (self.root / self.AUTH).write_text(f"{KEY1}\n{KEY2}\n")
            (self.root / self.STATION).unlink(missing_ok=True)
            if station is not None:
                (self.root / self.STATION).write_text(station)
            self.assertEqual(self.keys("remove", "station-1").returncode, 0)
            self.assertEqual(self.read(self.AUTH).splitlines(), [KEY2])
            self.assertEqual(self.keys("remove", "station-2").returncode, 3, "the last way in")
            self.assertEqual(self.read(self.AUTH).splitlines(), [KEY2])

    def test_named_does_not_hide_a_failure(self):
        named = KEY1.replace("station-1", "uh-0123456789")
        self.keys("add", named)
        self.keys("add", KEY2)
        blocked = self.root / (self.AUTH + ".new")
        blocked.mkdir()
        for _ in range(2):
            self.assertEqual(self.keys("named").returncode, 1)
        blocked.rmdir()
        self.assertEqual(self.keys("named").returncode, 0, "one was still to go")
        self.assertEqual(self.read(self.AUTH).splitlines(), [named])
        self.assertEqual(self.keys("named").returncode, 4)

    def upgrade(self, code):
        """Stands for `uhupgrade forget`: 0, 5 = not now, anything else = it failed. Every question leaves a line in `asked`."""
        path = self.root / "usr/bin/uhupgrade"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f'#!/bin/sh\necho "$*" >>"{self.root}/asked"\nexit {code}\n')
        path.chmod(0o755)

    def lists(self, station, auth):
        for name, keys in ((self.STATION, station), (self.AUTH, auth)):
            path = self.root / name
            path.unlink(missing_ok=True)
            if keys is not None:
                path.write_text("".join(key + "\n" for key in keys))

    def asked(self):
        path = self.root / "asked"
        said = path.read_text().split() if path.exists() else []
        path.unlink(missing_ok=True)
        return said

    def works(self):
        return self.read(self.AUTH).splitlines()

    def test_nobody_goes_before_the_packed_settings(self):
        """However a key is taken away: not now = 5, failed = 1, and it stays among those that may log in, with its name."""
        one, two = KEY1.replace("station-1", "uh-0123456789"), KEY2
        for how in (("apply",), ("remove", "station-2"), ("named",)):
            for code, answer in ((5, 5), (1, 1), (127, 1), (0, 0)):
                with self.subTest(how[0], forget=code):
                    self.lists([one] if how == ("apply",) else [one, two], [one, two])
                    self.upgrade(code)
                    for _ in range(2 if code else 1):
                        done = self.keys(*how)
                        self.assertEqual(done.returncode, answer, "asked again until it is done")
                        self.assertNotIn("not saved", done.stderr, "the real reason")
                        self.assertEqual(self.works(), [one, two] if code else [one])
                        self.assertIn("forget", self.asked())
                    self.upgrade(0)
                    self.assertEqual(self.keys("apply").returncode, 0, "whoever comes next goes on with it")
                    self.assertEqual(self.works(), [one])
                    self.asked()
                    self.assertEqual((self.keys("apply").returncode, self.asked()), (0, []), "and nothing is left to do")

    def test_new_keys_are_let_in_whatever_has_to_wait(self):
        for code, answer in ((5, 5), (1, 1)):
            self.upgrade(code)
            self.lists([KEY2], [KEY1])
            self.assertEqual(self.keys("apply").returncode, answer)
            self.assertEqual(self.works(), [KEY2, KEY1])
            self.lists([KEY2], [KEY1, KEY2])
            self.assertEqual(self.keys("add", KEY3).returncode, 0, "its own key may log in")
            self.assertEqual(self.works(), [KEY2, KEY3, KEY1])
            self.asked()
            self.lists([KEY1], [KEY1])
            self.assertEqual(self.keys("add", KEY2).returncode, 0)
            self.assertEqual(self.asked(), [], "nobody has to go")

    def test_a_list_put_back_during_a_trial(self):
        self.upgrade(5)
        self.lists([KEY1, KEY3], [KEY1, KEY2])
        self.assertEqual(self.keys("apply").returncode, 5)
        self.lists([KEY1, KEY2], self.works())
        self.assertEqual(self.keys("apply", "start").returncode, 5)
        self.assertEqual(sorted(self.works()), [KEY1, KEY2, KEY3], "nobody is shut out in a trial")
        self.lists([KEY1, KEY3], self.works())
        self.upgrade(0)
        self.assertEqual(self.keys("apply").returncode, 0)
        self.assertEqual(self.works(), [KEY1, KEY3])

    def test_without_a_working_key_the_list_comes_first(self):
        self.upgrade(5)
        for broken in (None, [], ["junk"]):
            self.lists([KEY1, KEY2], broken)
            self.assertEqual(self.keys("apply").returncode, 0)
            self.assertEqual(self.works(), [KEY1, KEY2])
        self.assertEqual(self.asked(), [])

    def test_the_start_goes_on_with_it_but_never_in_flight(self):
        self.upgrade(0)
        self.lists([KEY1], [KEY1, KEY2])
        mark = self.root / "etc/uhyliant/flying"
        mark.write_text("")
        self.assertEqual(self.keys("apply", "start").returncode, 5)
        self.assertEqual((self.works(), self.asked()), ([KEY1, KEY2], []))
        mark.unlink()
        self.assertEqual(self.keys("apply", "start").returncode, 0)
        self.assertEqual((self.works(), self.asked()), ([KEY1], ["forget"]))
        start = (OVERLAY / "etc/init.d/S02uhfirstboot").read_text()
        self.assertIn("uhkeys apply start\n", start)

    def test_a_key_that_only_the_list_has_is_not_forgotten_either(self):
        named = KEY1.replace("station-1", "uh-0123456789")
        for how in (("remove", "station-2"), ("named",)):
            for auth in (None, [named]):
                self.lists([named, KEY2], auth)
                self.upgrade(5)
                self.assertEqual(self.keys(*how).returncode, 5)
                self.assertEqual(self.works(), [named, KEY2])
                self.upgrade(0)
                self.assertEqual(self.keys("apply").returncode, 0)
                self.assertEqual(self.works(), [named])
                self.assertIn("forget", self.asked())

    def test_may_this_list_be_written(self):
        self.lists([KEY1], [KEY1, KEY2])
        for code, answer in ((5, 5), (3, 1), (0, 0)):
            self.upgrade(code)
            for text, gone in ((KEY1, True), (f"{KEY1}\n{KEY2}\n{KEY3}", False), ("", False)):
                done = self.run_it("usr/bin/uhkeys", "ready", stdin=text + "\n")
                self.assertEqual(done.returncode, answer if gone else 0)
                self.assertEqual(self.asked(), ["forget"] if gone else [])
            self.assertEqual(self.works(), [KEY1, KEY2], "it is only a question")

    def test_nothing_changes_while_a_firmware_update_runs(self):
        """It packs the settings and writes them elsewhere: a change made meanwhile would be gone, though «saved»."""
        self.keys("add", KEY1)
        self.keys("add", KEY2)
        lock = self.root / "tmp/uhupgrade.lock"
        lock.mkdir(parents=True)
        (lock / "pid").write_text(f"{os.getpid()}\n")
        with unittest.mock.patch.dict(os.environ, UHU_LOCK=lock.as_posix()):
            for args in (("add", KEY1.replace("station-1", "station-3")), ("remove", "station-1"), ("named",), ("apply",)):
                done = self.keys(*args)
                self.assertEqual((args[0], done.returncode), (args[0], 5), done.stderr)
            self.assertEqual(self.keys("list").stdout.splitlines(), [KEY1, KEY2])
            self.assertEqual(self.read(self.STATION).splitlines(), [KEY1, KEY2])
            # a list that a station has written already: the new key may log in, nobody goes
            self.lists([KEY2, KEY3], [KEY1, KEY2])
            self.assertEqual(self.keys("apply").returncode, 5)
            self.assertEqual(self.works(), [KEY2, KEY3, KEY1])
            self.lists([KEY1, KEY2], [KEY1, KEY2])
            (lock / "pid").unlink()
            self.assertEqual(self.keys("remove", "station-1").returncode, 0)

    def test_an_emptied_list_does_not_lock_everybody_out(self):
        self.keys("add", KEY1)
        (self.root / self.STATION).write_text("")
        self.assertEqual(self.keys("apply").returncode, 1, "nothing was taken away, and it does not say so")
        self.assertEqual(self.read(self.AUTH).splitlines(), [KEY1])


class FirstBoot(Base):
    def boot(self):
        return self.run_it("etc/init.d/S02uhfirstboot", "start")

    def put(self, name, value):
        (self.root / "env" / name).write_text(value + "\n")

    def test_everything_is_taken_and_then_leaves_the_boot_settings(self):
        self.put("uh_keys", f"{KEY1};{KEY2}")
        self.put("uh_id", "abc")
        self.put("uh_mark", "m1")
        self.put("uh_wg", WG_CONF)
        self.boot()
        self.assertEqual(self.read(Keys.AUTH).splitlines(), [KEY1, KEY2])
        self.assertEqual(self.read("etc/uhyliant-id").strip(), "abc")
        self.assertEqual(self.read("etc/uhyliant-flash").strip(), "m1")
        self.assertIn("endpoint=192.0.2.1:51847", self.read("etc/uhyliant/wg.conf"))
        self.assertEqual(self.read("etc/uhyliant/wg.key").strip(), "PRIVATE=")
        self.assertEqual(list((self.root / "env").iterdir()), [])

    def test_no_room_the_boot_settings_keep_what_was_not_saved(self):
        self.put("uh_keys", KEY1)
        self.put("uh_id", "abc")
        self.put("uh_mark", "m1")
        self.put("uh_wg", WG_CONF)
        names = (Keys.AUTH, Keys.STATION, "etc/uhyliant-id", "etc/uhyliant-flash", "etc/uhyliant/wg.conf",
                 "etc/uhyliant/wg.key")
        for rel in names:
            self.full(rel)
        self.boot()
        self.assertEqual({p.name for p in (self.root / "env").iterdir()}, {"uh_keys", "uh_id", "uh_mark", "uh_wg"})
        for rel in names:
            self.assertFalse((self.root / rel).exists(), f"{rel}: nothing rather than an empty file")
            (self.root / (rel + ".new")).unlink(missing_ok=True)
        self.boot()  # room again
        self.assertEqual(self.read(Keys.AUTH).splitlines(), [KEY1])
        self.assertEqual(list((self.root / "env").iterdir()), [])

    def test_junk_in_the_boot_settings_is_not_kept_for_ever(self):
        self.put("uh_keys", f"not a key;{KEY1}")
        self.put("uh_wg", "rm -rf /")
        self.boot()
        self.assertEqual(self.read(Keys.AUTH).splitlines(), [KEY1])
        self.assertEqual(list((self.root / "env").iterdir()), [])
        self.assertFalse((self.root / "etc/uhyliant/wg.conf").exists())

    def test_an_existing_key_of_the_camera_is_never_replaced(self):
        (self.root / "etc/uhyliant/wg.key").write_text("OLD=\n")
        self.boot()
        self.assertEqual(self.read("etc/uhyliant/wg.key").strip(), "OLD=")


class Shared(Base):
    def sh(self, code, stdin=""):
        done = subprocess.run([*SHELL, "-c", f'. "$UH_LIB"\n{code}'], input=stdin, capture_output=True, text=True,
                              env=self.env(), timeout=20)
        return done

    def notes(self, now, **files):
        for old in (self.root / "tmp").glob("uh_station*"):
            old.unlink()
        for name, (at, armed) in files.items():
            name = "uh_station" if name == "old" else f"uh_station.{name.lstrip('_')}"
            (self.root / "tmp" / name).write_text(f"at={at}\narmed={armed}\nstation=x\n")
        note = self.root / "tmp/uh_station"
        out = self.sh(f'armed_now "{note}" {now}; armed_last "{note}" {now}; echo "$ARMED $LAST $GROUND"').stdout
        *words, self.ground = out.split()
        return tuple(words)

    def test_any_fresh_armed_note_wins(self):
        A, B = "_0a1b2c3d", "_deadbeef0011"
        self.assertEqual(self.notes(100), ("-", "-"))
        self.assertEqual(self.notes(100, old=(90, 1)), ("1", "1"))
        self.assertEqual(self.notes(100, old=(90, 0)), ("0", "0"))
        self.assertEqual(self.notes(100, **{A: (50, 1), B: (99, 0)}), ("1", "1"))
        self.assertEqual(self.notes(100, **{A: (50, 1), "old": (99, "u")}), ("1", "1"))
        self.assertEqual(self.notes(100, **{A: (90, 0), B: (99, "u")}), ("u", "u"))
        self.assertEqual(self.ground, "1", "a station that reads the flight controller says «on the ground»")
        self.notes(100, **{A: (90, 0), B: (99, 1)})
        self.assertEqual(self.ground, "0")
        # the last word when nobody writes any more: an armed drone stays armed until somebody says «not»
        self.assertEqual(self.notes(900, old=(90, 1)), ("-", "1"))
        self.assertEqual(self.notes(900, **{A: (90, 1), B: (400, "u")}), ("-", "1"))
        self.assertEqual(self.notes(900, **{A: (90, 1), B: (400, 0)}), ("-", "0"))

    def test_strange_files_are_no_notes(self):
        for name in ("_xyz12345", "_ab", "_0a1b2c3d.new", "_new", "_" + "a" * 17):
            self.assertEqual(self.notes(100, **{name: (99, 1)}), ("-", "-"), name)
        self.assertEqual(self.notes(100, old=("junk", 1)), ("-", "-"))
        self.assertEqual(self.notes(100, old=(500, 1)), ("-", "-"), "from the future: another boot's")

    def test_an_answering_station_keeps_its_note_a_little_longer(self):
        """The station notes only every 60-80 s while its agent answers: no hole in between while armed."""
        self.assertEqual(self.notes(100, old=(25, 1))[0], "-")
        (self.root / "tmp/uhagent.heard").write_text("at=97\n")
        self.assertEqual(self.notes(100, old=(25, 1))[0], "1")
        self.assertEqual(self.notes(100, old=(25, "u"))[0], "u")
        self.assertEqual(self.notes(100, old=(25, 0))[0], "-", "«not armed» is never stretched")
        self.assertEqual(self.notes(200, old=(25, 1))[0], "-")

    def test_keep_writes_whole_or_not_at_all(self):
        path = self.root / "etc/file"
        self.assertEqual(self.sh(f'keep "{path}" 600', "one\ntwo\n").returncode, 0)
        self.assertEqual(path.read_text(), "one\ntwo\n")
        self.assertEqual(path.stat().st_mode & 0o777, 0o600)
        self.full("etc/file")
        self.assertNotEqual(self.sh(f'keep "{path}"', "three\n").returncode, 0)
        self.assertEqual(path.read_text(), "one\ntwo\n")
        self.assertFalse((self.root / "etc/file.new").is_symlink())

    def test_no_address_or_key_print_in_a_kept_log(self):
        key = "Kq" * 21 + "z="
        text = (
            "Dec 23 15:18:01 dropbear: Pubkey auth succeeded for root with ssh-ed25519 key SHA256:AbCdEf+/9 from "
            f"203.0.113.77:51000\nuhwg: hub [2001:db8:1:2:3:4:5:6]:51847 fe80::1 station added: {key} 10.48.0.2/32\n"
        )
        out = self.sh("mask", text).stdout
        for secret in ("203.0.113", "AbCdEf", "2001:db8", "fe80", key, "10.48"):
            self.assertNotIn(secret, out)
        self.assertIn("15:18:01 dropbear: Pubkey auth succeeded", out)


if __name__ == "__main__":
    unittest.main()
