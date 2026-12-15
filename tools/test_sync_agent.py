"""tools/sync_agent.py: the pin lines only (no network)."""

import unittest

import sync_agent as sa

LOCK = "OPENIPC_COMMIT=aaa\nSTATION_REPO=x/y\nAGENT_COMMIT=" + "1" * 40 + "\nOTHER=1\n"
MD5 = "a" * 32


class PinTest(unittest.TestCase):
    def test_the_agent_lines_change_and_the_md5_is_added(self):
        out = sa.pin(LOCK, "2" * 40, MD5)
        self.assertEqual(out, LOCK.replace("1" * 40, "2" * 40 + "\nAGENT_MD5=" + MD5))
        self.assertEqual(sa.lock_value(out, "STATION_REPO"), "x/y")
        again = sa.pin(out, "3" * 40, "b" * 32)
        self.assertEqual(sa.lock_value(again, "AGENT_MD5"), "b" * 32)
        self.assertEqual(again.count("AGENT_MD5="), 1)

    def test_a_short_commit_or_no_md5_is_refused(self):
        with self.assertRaises(ValueError):
            sa.pin(LOCK, "abc123", MD5)
        with self.assertRaises(ValueError):
            sa.pin(LOCK, "2" * 40, "")

    def test_the_lock_must_have_the_pin(self):
        with self.assertRaises(SystemExit):
            sa.pin("STATION_REPO=x/y\n", "2" * 40, MD5)


if __name__ == "__main__":
    unittest.main()
