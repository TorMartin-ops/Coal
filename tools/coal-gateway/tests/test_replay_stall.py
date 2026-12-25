"""The replay watchdog: a replay whose instruction count does not move is killed and reported as stalled; one that ends is done."""
import os
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
from coal_gateway import recorder  # noqa: E402


class StartFromASnapshot(unittest.TestCase):
    def args(self, mode, incoming, **kw):
        with tempfile.NamedTemporaryFile() as disk:
            return recorder._session_qemu_args(mock.Mock(RTC="r", qemu_binary=lambda: "q"), "/d", mode, "k", disk.name, 256, 1, 6, "root=ram", incoming=incoming, **kw)

    def test_a_recording_and_its_replay_both_wait_for_our_cont(self):
        """Started by QEMU itself at the end of the load, some recordings stopped in every replay (numbers: recorder._replay_once)."""
        for mode in ("record", "replay"):
            self.assertIn("-S", self.args(mode, "/snap"), mode)
            self.assertNotIn("-S", self.args(mode, None), "nobody would send the cont")

    def attempts(self, manifest):
        d = tempfile.mkdtemp()
        seen = []
        for n in ("rr.bin", "disk"):
            open(os.path.join(d, n), "w").close()
        m = dict({"console_sha256": "x", "snapshot_sha256": "s", "memory_mb": 256, "seed": 1, "shift": 6, "session_args": "a", "steps": []}, **manifest)
        with mock.patch.multiple(recorder, _qemu=lambda: mock.Mock(RTC="r", qemu_binary=lambda: "q"), load=lambda _: m, _check_build=lambda *a: None,
                                 _images=lambda b: ("k", os.path.join(d, "disk")), snapshot_file=lambda r, s: os.path.join(d, "disk"),
                                 sha256_file=lambda p: "s", _replay_once=lambda a, rep, snap: seen.append("-S" in a) or "stalled"):
            r = recorder.replay_session("b", d)
        self.assertFalse(r["identical"])
        return seen

    def test_every_attempt_starts_the_way_the_recording_did(self):
        self.assertEqual(self.attempts({"start": "cont"}), [True] * recorder.REPLAY_ATTEMPTS)

    def test_a_recording_that_does_not_say_is_tried_both_ways(self):
        self.assertEqual(self.attempts({}), [False, True, False])


class Watchdog(unittest.TestCase):
    def setUp(self):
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
