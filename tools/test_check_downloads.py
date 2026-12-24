"""check_downloads.py: every file the image is built from is the listed one."""

from __future__ import annotations

import hashlib
import tempfile
import unittest
from pathlib import Path

import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import boards  # noqa: E402
import check_downloads  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent


class CheckDownloads(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.dl = Path(folder.name)
        self.put("acl/acl-2.3.2.tar.xz", b"acl")
        self.put("acl/.lock", b"")
        self.put("waybeam/git/objects/ab", b"a clone, not built from")
        self.put("waybeam/git.readme", b"")
        self.wanted = {"acl/acl-2.3.2.tar.xz": hashlib.sha256(b"acl").hexdigest()}

    def put(self, name, data):
        path = self.dl / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    def test_the_listed_files_pass(self):
        self.assertEqual(check_downloads.problems(self.dl, self.wanted), [])

    def test_a_changed_or_unlisted_file_stops_the_build(self):
        self.put("acl/acl-2.3.2.tar.xz", b"something else")
        self.put("sensors/sensors-HEAD.tar.gz", b"today's")
        text = "\n".join(check_downloads.problems(self.dl, self.wanted))
        self.assertIn("changed: ", text)
        self.assertIn("not in the list: ", text)
        self.assertIn(hashlib.sha256(b"today's").hexdigest(), text, "ready to be put into the list after a look")

    def test_a_listed_file_that_was_not_needed_is_no_fault(self):
        """Buildroot takes cmake from the machine when it has one, and downloads it only when it has none."""
        self.wanted["cmake/cmake-3.28.3.tar.gz"] = "0" * 64
        self.assertEqual(check_downloads.problems(self.dl, self.wanted), [])

    def test_an_old_cache_is_cleaned_before_the_downloads(self):
        self.put("acl/acl-2.3.2.tar.xz", b"something else")
        self.put("acl/acl-2.2.tar.xz", b"an old version")
        check_downloads.prune(self.dl, self.wanted)
        self.assertEqual([p.name for p in (self.dl / "acl").iterdir()], [".lock"])
        self.assertTrue((self.dl / "waybeam/git/objects/ab").exists())

    def test_the_repositorys_own_list(self):
        wanted = check_downloads.read_list(ROOT / "downloads.sha256")
        self.assertGreater(len(wanted), 30)
        self.assertFalse([name for name in wanted if "HEAD" in name], "a moving branch is no pinned source")
        toolchains = {k.split("/")[-1]: v for k, v in wanted.items() if k.startswith("toolchain-external-custom/")}
        families = [boards.read_conf(p, boards.FAMILY_KEYS) for p in sorted((ROOT / "uhyliant/families").glob("*/family.conf"))]
        self.assertEqual(toolchains, {f["TOOLCHAIN_URL"].split("/")[-1]: f["TOOLCHAIN_SHA256"] for f in families})
        for family in families:
            self.assertIn(f"linux/{family['LINUX_COMMIT']}.tar.gz", wanted)


if __name__ == "__main__":
    unittest.main()
