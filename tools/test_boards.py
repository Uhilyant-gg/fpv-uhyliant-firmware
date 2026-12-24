"""The boards (tools/boards.py): the SSC30KQ image keeps its config, a wrong board stops before an hour of building."""

from __future__ import annotations

import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import boards  # noqa: E402
import rendered  # noqa: E402

ROOT = boards.ROOT
MIB = 1024 * 1024
SPEC = importlib.util.spec_from_file_location("waybeam_apply", ROOT / "uhyliant/waybeam/apply.py")
apply = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(apply)


class Boards(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="boards-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        for part in ("boards", "families", "configs"):
            shutil.copytree(ROOT / "uhyliant" / part, self.root / "uhyliant" / part)

    def change(self, board, **values):
        path = self.root / "uhyliant/boards" / f"{board}.conf"
        text = path.read_text(encoding="utf8")
        for key, value in values.items():
            text = re.sub(rf"^{key}=.*$", f"{key}={value}", text, flags=re.M)
        path.write_text(text, encoding="utf8")

    def refused(self, board, needle, **values):
        self.change(board, **values)
        with self.assertRaises(boards.BoardError) as caught:
            boards.load(board, self.root)
        self.assertIn(needle, str(caught.exception))

    def test_every_board_is_whole_and_only_the_checked_one_is_built_for_everybody(self):
        self.assertEqual(boards.matrix(), ["ssc30kq_uhyliant"])
        self.assertEqual(boards.matrix("experimental"), ["ssc30kd_uhyliant", "ssc338q_uhyliant"])
        self.assertEqual(sorted(boards.matrix("all")), boards.names())

    def test_a_new_board_of_a_known_family_is_one_short_file(self):
        text = (self.root / "uhyliant/boards/ssc338q_uhyliant.conf").read_text(encoding="utf8")
        (self.root / "uhyliant/boards/ssc338q_imx415_uhyliant.conf").write_text(
            text.replace("SENSOR=imx335", "SENSOR=imx415"), encoding="utf8"
        )
        self.assertIn('BR2_OPENIPC_SNS_MODEL="imx415"', boards.defconfig("ssc338q_imx415_uhyliant", self.root))

    def test_the_config_names_the_boards_chip(self):
        for name in boards.names():
            text = boards.defconfig(name)
            board = boards.load(name)
            self.assertIn(f'BR2_OPENIPC_SOC_MODEL="{board["SOC"]}"\n', text)
            self.assertNotIn("@", re.sub(r"#.*", "", text), "every mark filled in")
            keys = re.findall(r"^(BR2_\w+)=", text, re.M)
            self.assertEqual(len(keys), len(set(keys)), "a line of one part never overrides another part's")

    def test_a_wrong_board_is_refused(self):
        self.refused("ssc338q_uhyliant", "STATE is one of", STATE="released")
        self.refused("ssc338q_uhyliant", "IRCUT_PINS", STATE="experimental", IRCUT_PINS="23")
        self.refused("ssc338q_uhyliant", "IRCUT_PINS", IRCUT_PINS="23,23")
        self.refused("ssc338q_uhyliant", "WITHOUT", IRCUT_PINS="23,24", WITHOUT="sound")
        self.refused("ssc338q_uhyliant", "no layout for a flash of 8 MB", WITHOUT="", FLASH_MB="8")
        self.refused("ssc338q_uhyliant", "SENSOR is not given", FLASH_MB="16", SENSOR="")
        with self.assertRaises(boards.BoardError):
            boards.load("ssc999_uhyliant")

    def test_a_family_not_ported_yet(self):
        """infinity6c (SSC377DE, SSC377QE): the place is there, a build is not (its README_UA.md says what is missing)."""
        self.refused("ssc338q_uhyliant", "not ported to the family infinity6c", FAMILY="infinity6c")
        conf = self.root / "uhyliant/families/infinity6e/family.conf"
        text = conf.read_text(encoding="utf8")
        folder = self.root / "uhyliant/families/infinity6c"
        folder.mkdir(exist_ok=True)
        (folder / "family.conf").write_text(text.replace("WAYBEAM=star6e", "WAYBEAM=maruko"), encoding="utf8")
        self.refused("ssc338q_uhyliant", "written for star6e only")
        (folder / "family.conf").write_text(text.replace("AGENT=armv7", "AGENT=aarch64"), encoding="utf8")
        self.refused("ssc338q_uhyliant", "no agent for aarch64")

    def test_the_kept_ram_leaves_room_for_the_video(self):
        """0x25000000 (256 MiB boards) on a 128 MiB board: 46.9 MiB above it, the media heap needs 78.6: no video."""
        self.refused("ssc30kd_uhyliant", "there would be no video", RAMOOPS_ADDR="0x25000000")
        self.refused("ssc30kd_uhyliant", "no media heap known", RAMOOPS_ADDR="0x22000000", RAM_MB="100")
        self.refused("ssc30kd_uhyliant", "U-Boot loads a file", RAM_MB="128", RAMOOPS_ADDR="0x21800000")
        self.refused("ssc30kd_uhyliant", "whole MiB", RAMOOPS_ADDR="0x22000800")
        self.change("ssc30kd_uhyliant", RAMOOPS_ADDR="")
        self.assertNotIn("linux-ramoops", boards.defconfig("ssc30kd_uhyliant", self.root))
        self.assertIn('PATCH="$(BR2_EXTERNAL_GENERAL_PATH)/package/uhyliant-base/linux-reboot-state.patch ',
                      boards.defconfig("ssc30kd_uhyliant", self.root))

    def test_the_boards_values_in_our_scripts_and_patches(self):
        """SSC30KQ: the very lines the image had before the boards came apart."""
        ours = rendered.overlay()
        self.assertIn('BOARD_PINS="23,24"  # ssc30kq_uhyliant (the only board this image is built for)\n',
                      (ours / "usr/bin/uhircut").read_text(encoding="utf8"))
        boot = (ours / "etc/init.d/S03uhlastboot").read_text(encoding="utf8")
        self.assertIn("\nPOWER_REG=0x1F000C04 # PMPOR", boot)
        self.assertIn("\nWDT_REG=0x1F006008   # WDT", boot)
        changed = [p for p in rendered.SOURCE.rglob("*") if p.is_file()
                   and p.read_bytes() != (ours / p.relative_to(rendered.SOURCE)).read_bytes()]
        self.assertEqual(sorted(p.relative_to(rendered.SOURCE).as_posix() for p in changed),
                         sorted(boards.RENDERED), "check_image.py looks at these for a mark left behind")
        for name, node, reg in (("ssc30kq_uhyliant", "ramoops@25000000", "<0x25000000 0x100000>"),
                                ("ssc30kd_uhyliant", "ramoops@22000000", "<0x22000000 0x100000>")):
            linux = self.root / name
            shutil.copytree(ROOT / "uhyliant/families/infinity6e/linux", linux)
            self.assertEqual(boards.render(boards.load(name), linux), ["linux-ramoops.patch"])
            text = (linux / "linux-ramoops.patch").read_text(encoding="utf8")
            self.assertIn(node, text)
            self.assertIn(reg, text)

    def test_the_shell_reads_the_boards_values(self):
        lines = boards.env(boards.load("ssc30kd_uhyliant"))
        self.assertIn("UH_WAYBEAM_WITHOUT=zone,camera2\n", lines)
        self.assertIn("BOARD_STATE=experimental\n", lines)
        self.assertIn("BOARD_STATE=supported\n", boards.env(boards.load("ssc30kq_uhyliant")))

    def test_waybeam_without_the_zone_and_camera_2(self):
        self.assertEqual(apply.edits_without([]), apply.EDITS, "SSC30KQ: not a byte of our Waybeam changes")
        text = "".join(new for _, _, new in apply.edits_without(["zone", "camera2"]))
        self.assertNotIn("uh_pip_start(", text)
        self.assertNotIn("uh_zone_start(", text)
        for still in ("uh_flicker_start();", "uh_picture_start();", "uh_fps_start(", "uh_zone_stop();", "uh_pip_stop();"):
            self.assertIn(still, text)
        with self.assertRaises(SystemExit):
            apply.edits_without(["sound"])

    def test_the_release_files(self):
        built, out = self.root / "built", self.root / "image"
        for name in ("ssc30kq_uhyliant", "ssc338q_uhyliant"):
            (built / name).mkdir(parents=True)
            for file in ("firmware.bin", "manifest.json", "os-release", f"uhiles.{name[:-9]}-nor-split.tgz"):
                (built / name / file).write_text(f"{name} {file}")
        first = ["firmware.bin", "manifest.json", "os-release", "uhiles.ssc30kq-nor-split.tgz"]
        self.assertEqual(boards.release(built, out, self.root), [*first, "SHA256SUMS"], "an experimental board stays out")
        self.assertEqual(len((out / "SHA256SUMS").read_text().splitlines()), 2)
        self.change("ssc338q_uhyliant", STATE="supported")
        names = boards.release(built, self.root / "two", self.root)
        self.assertEqual(sorted(names), sorted([*first, "firmware.ssc338q.bin", "manifest.ssc338q.json",
                                                "os-release.ssc338q", "uhiles.ssc338q-nor-split.tgz", "SHA256SUMS"]))
        self.assertEqual((self.root / "two/firmware.bin").read_text(), "ssc30kq_uhyliant firmware.bin")

    def test_from_the_command_line(self):
        with mock.patch.dict(os.environ, PYTHONIOENCODING="utf8"):
            done = subprocess.run([sys.executable, str(ROOT / "tools/boards.py"), "matrix"], capture_output=True, text=True)
            self.assertEqual(json.loads(done.stdout), ["ssc30kq_uhyliant"])
            done = subprocess.run([sys.executable, str(ROOT / "tools/boards.py"), "env", "nobody"], capture_output=True,
                                  text=True, encoding="utf8")
        self.assertEqual(done.returncode, 1, "build.sh stops here")
        self.assertIn("no such board", done.stderr)


if __name__ == "__main__":
    unittest.main()
