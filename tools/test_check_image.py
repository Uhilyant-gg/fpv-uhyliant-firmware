import hashlib
import io
import json
import struct
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import check_image  # noqa: E402


# An ELF header (32-bit, little endian) of type ET_DYN: the station's static-pie agent build.
HARDENED_AGENT = b"\x7fELF\x01\x01\x01" + b"\0" * 9 + struct.pack("<H", 3) + b"station build"
AGENT_MD5 = hashlib.md5(HARDENED_AGENT).hexdigest()


def uimage(body: bytes) -> bytes:
    return struct.pack(">IIII", 0x27051956, 0, 0, len(body)) + b"\0" * 48 + body


def firmware(kernel: int = 2000 * 1024, rootfs: int = 5000) -> bytes:
    """A uImage of kernel bytes and, at the next 64 KiB, a squashfs that says it has rootfs bytes."""
    head = uimage(b"k" * (kernel - 64))
    head += b"\0" * (-len(head) % 65536)
    return head + b"hsqs" + b"\0" * 36 + struct.pack("<Q", rootfs) + b"r" * (rootfs - 48)


def package(path: Path, *names: str, **files: bytes) -> None:
    with tarfile.open(path, "w:gz") as tar:
        for name, data in {**{name: b"x" for name in names}, **files}.items():
            info = tarfile.TarInfo(name)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))


class CheckImage(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.out = self.tmp / "out"
        self.target = self.tmp / "target"
        self.out.mkdir()
        (self.out / "firmware.bin").write_bytes(firmware())
        (self.out / "os-release").write_text(
            'NAME=Uhiles\nPRETTY_NAME="Uhiles 0.1.0"\nVERSION=0.1.0\nBUILD_OPTION=uhyliant\nUHYLIANT_VERSION=0.1.0\n'
        )
        tool = b"#!/bin/sh\narmed_now() {\n"
        package(self.out / "uhiles.ssc30kq-nor-split.tgz", "firmware.bin.ssc30kq", "uhversion", "uhplatform", uhupgrade=tool)
        for rel in check_image.REQUIRED:
            path = self.target / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("x")
            path.chmod(0o755)
        for rel, words in check_image.HOOKS.items():
            path = self.target / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(f"#!/bin/sh\n/usr/bin/{words}\n")
        (self.target / "etc/shadow").write_text("root:*:19477::::::\n")
        (self.target / "etc/init.d/S50dropbear").write_text(
            'DAEMON_ARGS="-R -k -K 300 -s -g"\nlisten=$(/usr/bin/uhssh args)\n'
        )
        (self.target / "etc/init.d/S95waybeam").write_text('"$DAEMON_PATH" >>"$LOG_PATH" 2>&1 &\n')
        (self.target / "usr/bin/uhagent").write_bytes(HARDENED_AGENT)
        (self.target / "etc/waybeam.json").write_text(
            json.dumps(
                {
                    "outgoing": {"server": "", "connectedUdp": False, "maxPayloadSize": 1360},
                    "discovery": {"enabled": False},
                    "video0": {"resilience": "uhyliant", "qpDelta": 0},
                    "audio": {"enabled": True, "codec": "opus", "volume": 67},
                    "snapshot": {"enabled": True},
                }
            )
        )
        (self.target / "usr/share/uhyliant/waybeam-image.conf").write_text(
            "# comment\n.discovery.enabled false\n.snapshot.enabled true\n.video0.resilience \"uhyliant\"\n"
            ".video0.qpDelta 0\n.audio.enabled true\n.audio.codec \"opus\"\n.audio.volume 67\n"
            ".outgoing.connectedUdp false\n.outgoing.maxPayloadSize 1360\n"
        )
        (self.target / "usr/share/uhyliant/venc-min-kbps").write_text("64\n")
        (self.target / "usr/share/uhyliant/keys").mkdir(parents=True)
        uvc = self.target / "lib/modules/4.9.84/kernel/drivers/media/usb/uvc/uvcvideo.ko"
        uvc.parent.mkdir(parents=True)
        uvc.write_bytes(b"ko")
        for rel in check_image.LASTBOOT_MODULES:
            ko = self.target / "lib/modules/4.9.84/kernel" / rel
            ko.parent.mkdir(parents=True, exist_ok=True)
            ko.write_bytes(b"ko")
        ipv6 = self.target / "lib/modules/4.9.84/kernel/net/ipv6/ipv6.ko"
        ipv6.parent.mkdir(parents=True)
        ipv6.write_bytes(b"ko")
        (self.target / "usr/bin/waybeam").write_bytes(
            b"ELF.../api/v1/pip.../api/v1/zone.../api/v1/flicker.../api/v1/picture.../api/v1/usbctl...uhyliant...invalid IP address.../tmp/uhvenc-floor..."
        )
        (self.target / "etc/openipc_banner").write_text("Uhiles ... built on OpenIPC\n")

    def check(self, version=None):
        return check_image.check("ssc30kq_uhyliant", self.out, self.target, agent_md5=AGENT_MD5, version=version)

    def test_good_image(self):
        info, errors = self.check()
        self.assertEqual(errors, [])
        self.assertEqual(info["kernel_size"], 2000 * 1024)

    def test_every_script_of_ours_is_required(self):
        """Audit 2.1.48 W17: an image without the network or the video watcher passed."""
        overlay = Path(__file__).resolve().parent.parent / "uhyliant/package/uhyliant-base/overlay"
        ours = [p.relative_to(overlay).as_posix() for p in overlay.rglob("*") if p.is_file()]
        ours = [p for p in ours if p.startswith(("etc/init.d/", "usr/bin/", "usr/share/udhcpc/")) or p.endswith(".sh")]
        self.assertGreater(len(ours), 25)
        self.assertEqual([p for p in ours if p not in check_image.REQUIRED], [])

    @unittest.skipIf(sys.platform == "win32", "file modes")
    def test_a_program_that_cannot_be_executed(self):
        for rel in ("usr/bin/uhnetwatch", "etc/init.d/S96uhwbwatch", "usr/share/udhcpc/default.script.d/uhwg"):
            (self.target / rel).chmod(0o644)
            _, errors = self.check()
            self.assertIn(f"not executable: {rel}", errors)
            (self.target / rel).chmod(0o755)

    def test_nothing_in_the_boot_waits_for_internet_time(self):
        """Audit 2.1.48 W2: up to 10 s at every boot without internet, everything after the network waited."""
        for rel, line in (
            ("usr/share/udhcpc/default.script", "\t\ttimeout -k 2 10 ntpd -q -N -n"),
            ("usr/share/udhcpc/default.script.d/uhwg", "ntpd -q"),
            ("etc/init.d/S42uhwg", "busybox ntpd -q -n -p 192.0.2.1"),
            ("etc/init.d/S99other", "rdate -s time.example.org"),
            ("etc/network/if-up.d/time", "/usr/sbin/ntpdate pool"),
        ):
            path = self.target / rel
            was = path.read_text() if path.exists() else None
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(f"#!/bin/sh\n# ntpd in a comment is fine\n{line}\n")
            _, errors = self.check()
            self.assertTrue(any("internet time" in e and rel in e for e in errors), (rel, errors))
            path.write_text("#!/bin/sh\n# ntpd in a comment is fine\n") if was is None else path.write_text(was)
        self.assertEqual(self.check()[1], [])

    def test_the_video_services_log_can_be_cut_short(self):
        (self.target / "etc/init.d/S95waybeam").write_text('"$DAEMON_PATH" > "$LOG_PATH" 2>&1 &\n')
        self.assertTrue(any("waybeam.log" in e for e in self.check()[1]))

    def test_version_is_ours(self):
        (self.out / "os-release").write_text(
            'NAME=Uhiles\nPRETTY_NAME="Uhiles 0.1.0"\nVERSION=-gc81d41a-dirty\nBUILD_OPTION=uhyliant\nUHYLIANT_VERSION=0.1.0\n'
        )
        _, errors = self.check()
        self.assertTrue(any("VERSION must be our version" in e for e in errors), errors)

    def test_image_conf_sets_sound_and_snapshot(self):
        conf = self.target / "usr/share/uhyliant/waybeam-image.conf"
        conf.write_text(conf.read_text().replace(".audio.enabled true\n", ""))
        _, errors = self.check()
        self.assertTrue(any("must set .audio.enabled" in e for e in errors), errors)

    def test_image_conf_leaves_live_keys(self):
        conf = self.target / "usr/share/uhyliant/waybeam-image.conf"
        conf.write_text(conf.read_text() + ".video0.bitrate 4096\n")
        _, errors = self.check()
        self.assertTrue(any("must not set .video0.bitrate" in e for e in errors), errors)

    def test_image_conf_matches_waybeam_json(self):
        conf = self.target / "usr/share/uhyliant/waybeam-image.conf"
        conf.write_text(conf.read_text().replace(".snapshot.enabled true", ".snapshot.enabled false"))
        _, errors = self.check()
        self.assertTrue(any(".snapshot.enabled differs" in e for e in errors), errors)

    def test_named_uhiles(self):
        (self.out / "os-release").write_text("NAME=Buildroot\nBUILD_OPTION=uhyliant\nUHYLIANT_VERSION=0.1.0\n")
        (self.out / "openipc.ssc30kq-nor-uhyliant-split.tgz").write_bytes(b"tgz")
        (self.target / "etc/openipc_banner").unlink()
        _, errors = self.check()
        self.assertTrue(any("Uhiles (NAME" in e for e in errors))
        self.assertTrue(any("login banner" in e for e in errors))
        self.assertTrue(any("uhiles.<soc>" in e for e in errors))

    def test_password_or_blank_login_refused(self):
        (self.target / "etc/shadow").write_text("root::19477::::::\n")
        (self.target / "etc/init.d/S50dropbear").write_text('DAEMON_ARGS="-R -B -k -p 22"\n')
        _, errors = self.check()
        self.assertTrue(any("no password" in e for e in errors))
        self.assertTrue(any("dropbear" in e for e in errors))

    def test_majestic_and_private_key_refused(self):
        majestic = self.target / "usr/bin/majestic"
        majestic.write_text("x")
        (self.target / "etc/key").write_text("-----BEGIN OPENSSH PRIVATE KEY-----\n")
        _, errors = self.check()
        self.assertTrue(any("majestic" in e for e in errors))
        self.assertTrue(any("private key" in e for e in errors))

    def test_picture_in_picture_needed(self):
        (self.target / "lib/modules/4.9.84/kernel/drivers/media/usb/uvc/uvcvideo.ko").unlink()
        (self.target / "usr/bin/waybeam").write_bytes(b"ELF")
        _, errors = self.check()
        self.assertTrue(any("uvcvideo" in e for e in errors))
        self.assertTrue(any("/api/v1/pip" in e for e in errors))
        self.assertTrue(any("/api/v1/zone" in e for e in errors), "the zone window in our Waybeam too")
        self.assertTrue(any("/api/v1/flicker" in e for e in errors), "anti-flicker in our Waybeam too")
        self.assertTrue(any("/api/v1/picture" in e for e in errors), "picture settings in our Waybeam too")
        self.assertTrue(any("/api/v1/usbctl" in e for e in errors), "camera 2's picture settings in our Waybeam too")

    def test_ipv6_needed(self):
        """Owner, 2026-12-08: «Увімкни ipv6» — the kernel module and Waybeam sending to an IPv6 address."""
        (self.target / "lib/modules/4.9.84/kernel/net/ipv6/ipv6.ko").unlink()
        (self.target / "usr/bin/waybeam").write_bytes(b"ELF.../api/v1/pip.../api/v1/flicker...uhyliant...")
        _, errors = self.check()
        self.assertTrue(any("ipv6.ko" in e for e in errors))
        self.assertTrue(any("IPv6 address" in e for e in errors))

    def test_intra_refresh_needed(self):
        """Owner, 2026-12-07: no full frame every second (the 1 Hz stutter); a full frame only on the station's ask."""
        (self.target / "etc/waybeam.json").write_text(
            json.dumps({"outgoing": {"server": ""}, "video0": {"resilience": "off", "qpDelta": -12}})
        )
        (self.target / "usr/bin/waybeam").write_bytes(b"ELF.../api/v1/pip.../api/v1/flicker...")
        _, errors = self.check()
        self.assertTrue(any("resilience uhyliant" in e for e in errors))
        self.assertTrue(any("preset «uhyliant»" in e for e in errors))

    def test_video_fits_the_wireguard_tunnel(self):
        """Owner's drone, 2026-12-10: no video with the WireGuard type. A connected socket kept the camera's LAN source
        address after the station pointed the video at the tunnel live; 1400-byte payloads were split in two there."""
        for outgoing, needle in (
            ({"server": "", "connectedUdp": True, "maxPayloadSize": 1360}, "connectedUdp false"),
            ({"server": "", "maxPayloadSize": 1360}, "connectedUdp false"),
            ({"server": "", "connectedUdp": False, "maxPayloadSize": 1400}, "maxPayloadSize must be"),
        ):
            cfg = {"outgoing": outgoing, "video0": {"resilience": "uhyliant", "qpDelta": 0}}
            (self.target / "etc/waybeam.json").write_text(json.dumps(cfg))
            _, errors = self.check()
            self.assertTrue(any(needle in e for e in errors), (outgoing, errors))
        conf = self.target / "usr/share/uhyliant/waybeam-image.conf"
        conf.write_text(conf.read_text().replace(".outgoing.connectedUdp false\n", ""))
        _, errors = self.check()
        self.assertTrue(any("must set .outgoing.connectedUdp" in e for e in errors), errors)

    def test_lowered_bitrate_floor_needed(self):
        """Owner, 2026-12-09: «0,5 Мбіт/с» must really be 0.5: Waybeam's 1000 kbit/s floor lowered and published."""
        (self.target / "usr/share/uhyliant/venc-min-kbps").write_text("1000\n")
        (self.target / "usr/bin/waybeam").write_bytes(b"ELF.../api/v1/pip.../api/v1/flicker...uhyliant...")
        _, errors = self.check()
        self.assertTrue(any("venc-min-kbps" in e for e in errors))
        self.assertTrue(any("uh_venc_floor.h" in e for e in errors))

    def test_lastboot_modules_needed(self):
        (self.target / "lib/modules/4.9.84/kernel/fs/pstore/ramoops.ko").unlink()
        _, errors = self.check()
        self.assertTrue(any("ramoops.ko" in e for e in errors))

    def test_agent_is_the_stations_build(self):
        info, errors = self.check()
        self.assertEqual(errors, [])
        self.assertEqual(info["agent_md5"], AGENT_MD5, "for the station's firmware_pin agent_md5")
        agent = self.target / "usr/bin/uhagent"
        agent.write_bytes(HARDENED_AGENT.replace(struct.pack("<H", 3), struct.pack("<H", 2), 1))
        _, errors = self.check()
        self.assertTrue(any("PIE" in e for e in errors), errors)
        agent.write_bytes(HARDENED_AGENT + b"stripped again")
        _, errors = self.check()
        self.assertTrue(any("AGENT_MD5" in e for e in errors), errors)
        _, errors = check_image.check("ssc30kq_uhyliant", self.out, self.target)
        self.assertTrue(any("no AGENT_MD5" in e for e in errors), errors)

    def test_a_tagged_build_carries_the_tag_number(self):
        _, errors = self.check(version="0.1.0")
        self.assertEqual(errors, [])
        _, errors = self.check(version="2.1.25")
        self.assertTrue(any("2.1.25" in e for e in errors), errors)

    def test_ssh_not_on_every_address(self):
        (self.target / "etc/init.d/S50dropbear").write_text('DAEMON_ARGS="-R -k -p 22 -K 300 -s -g"\n')
        _, errors = self.check()
        self.assertTrue(any("uhssh" in e for e in errors), errors)

    def test_each_part_of_a_copy_has_its_own_limit(self):
        for kernel, rootfs, words in (
            (2048 * 1024 + 1, 5000, "kernel"),
            (1984 * 1024, 5000, "leave"),  # the root would lie one block lower in a camera with one copy
            (2000 * 1024, 5120 * 1024 + 1, "root file system"),
        ):
            (self.out / "firmware.bin").write_bytes(firmware(kernel, rootfs))
            _, errors = self.check()
            self.assertEqual(len(errors), 1, errors)
            self.assertIn(words, errors[0])
        (self.out / "firmware.bin").write_bytes(firmware(2048 * 1024, 5120 * 1024))
        info, errors = self.check()
        self.assertEqual((info["kernel_left_kib"], info["rootfs_left_kib"], errors), (0, 0, []))

    def test_no_squashfs_behind_the_kernel(self):
        (self.out / "firmware.bin").write_bytes(uimage(b"k" * 1000) + b"r" * 100000)
        self.assertTrue(any("squashfs" in e for e in self.check()[1]))

    def test_the_package_brings_the_tool(self):
        package(self.out / "uhiles.ssc30kq-nor-split.tgz", "firmware.bin.ssc30kq")
        errors = self.check()[1]
        for name in check_image.PACKAGE_MEMBERS:
            self.assertTrue(any(f"no {name}" in e for e in errors), name)

    def test_the_package_s_tool_needs_no_other_file(self):
        """An image up to 2.1.48 has no uh.sh: the tool that comes with the package must hold it."""
        image = "firmware.bin.ssc30kq"
        read = b'#!/bin/sh\n. "${UH_LIB:-/usr/share/uhyliant/uh.sh}"\n'
        for tool, good in ((read, False), (b"#!/bin/sh\narmed_now() {\n", True), (read + b"armed_now() {\n", False)):
            package(self.out / "uhiles.ssc30kq-nor-split.tgz", image, "uhversion", "uhplatform", uhupgrade=tool)
            self.assertEqual(any("older camera" in e for e in self.check()[1]), not good, tool)

    def test_init_and_sysupgrade_ask_uhupgrade(self):
        (self.target / "init").write_text("#!/bin/sh\n")
        self.assertTrue(any("/init does not call" in e for e in self.check()[1]))

    def test_no_script_of_ours_hides_a_file_of_the_image(self):
        script = self.target / "usr/bin/uhbad"
        (self.target / "etc/hosts").write_text("x")
        for line in (
            "echo x >/etc/hosts",
            'F=/etc/hosts\necho x >>"$F"',
            "mv /tmp/x /etc/hosts",
            "sed -i 's/a/b/' /etc/hosts",
            "F=${UH_HOSTS:-/etc/hosts}\ncat /tmp/x | tee ${F}",
            'R=${UH_ROOT:-} # tests\nF=$R/etc/hosts\necho x | keep "$F" 600',
        ):
            script.write_text(f"#!/bin/sh\n{line}\n")
            self.assertTrue(any("/etc/hosts" in e for e in self.check()[1]), line)
        for line in ("echo x >/etc/uhyliant/new", "# echo x >/etc/hosts", "cp /etc/hosts /tmp/x", "cat /etc/hosts"):
            script.write_text(f"#!/bin/sh\n{line}\n")
            self.assertEqual(self.check()[1], [], line)


if __name__ == "__main__":
    unittest.main()
