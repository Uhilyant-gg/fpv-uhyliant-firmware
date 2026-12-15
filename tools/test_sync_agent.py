"""tools/sync_agent.py: the pin line only (no network)."""

import unittest

import sync_agent as sa

LOCK = "OPENIPC_COMMIT=aaa\nSTATION_REPO=x/y\nAGENT_COMMIT=" + "1" * 40 + "\nOTHER=1\n"


class PinTest(unittest.TestCase):
    def test_only_the_agent_line_changes(self):
        out = sa.pin(LOCK, "2" * 40)
        self.assertEqual(out, LOCK.replace("1" * 40, "2" * 40))
        self.assertEqual(sa.lock_value(out, "STATION_REPO"), "x/y")

    def test_a_short_commit_is_refused(self):
        with self.assertRaises(ValueError):
            sa.pin(LOCK, "abc123")

    def test_the_lock_must_have_the_pin(self):
        with self.assertRaises(SystemExit):
            sa.pin("STATION_REPO=x/y\n", "2" * 40)


if __name__ == "__main__":
    unittest.main()
