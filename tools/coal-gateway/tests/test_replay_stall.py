"""The replay watchdog: a replay whose instruction count does not move is killed and reported as stalled; one that ends is done."""
import os
import subprocess
import sys
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
from coal_gateway import recorder  # noqa: E402


class Watchdog(unittest.TestCase):
    def setUp(self):
        import tempfile
        self.rep = tempfile.mkdtemp()

    def test_a_replay_that_does_not_move_is_stalled_and_killed(self):
        with mock.patch.object(recorder, "REPLAY_STALL_S", 2), mock.patch.object(recorder, "_replay_icount", return_value=1234):
            self.assertEqual(recorder._replay_once(["sleep", "300"], self.rep, None), "stalled")

    def test_a_replay_whose_count_moves_is_not_stalled(self):
        counts = iter(range(1, 1000))
        with mock.patch.object(recorder, "REPLAY_STALL_S", 2), mock.patch.object(recorder, "_replay_icount", side_effect=lambda s: next(counts)):
            self.assertEqual(recorder._replay_once(["sleep", "8"], self.rep, None), "done")

    def test_a_replay_that_ends_is_done(self):
        with mock.patch.object(recorder, "_replay_icount", return_value=None):
            self.assertEqual(recorder._replay_once(["true"], self.rep, None), "done")


if __name__ == "__main__":
    unittest.main()
