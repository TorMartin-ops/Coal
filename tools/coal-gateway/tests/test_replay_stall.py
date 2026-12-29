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


class ClockWarpTimer(unittest.TestCase):
    """The cause of the stalls: a snapshot that loads with QEMU's clock-warp timer armed (see recorder._disarm_warp_timer)."""

    HEAD = recorder.WARP_TIMER + b"\0\0\0\1"

    def snapshot(self, data):
        f = tempfile.NamedTemporaryFile()
        self.addCleanup(f.close)
        f.write(data)
        f.flush()
        return f.name

    def disarm(self, data):
        path = self.snapshot(data)
        armed = recorder._disarm_warp_timer(path)
        with open(path, "rb") as f:
            return armed, f.read()

    def test_the_timer_is_taken_out_and_nothing_else_changes(self):
        ram = b"guest memory " + self.HEAD + b"0123456789abcdef" + b" more"          # a guest that holds the same bytes keeps them
        tail = b'\x7e {"vmsd_name": "timer/icount/warp_timer"}'
        fields = (883586250).to_bytes(8, "big") + (884563368).to_bytes(8, "big")
        self.assertEqual(self.disarm(ram + self.HEAD + fields + tail), (True, ram + self.HEAD + b"\xff" * 16 + tail))

    def test_a_timer_that_is_not_armed_stays_so(self):
        data = b"x" + self.HEAD + b"\xff" * 16 + b"y"
        self.assertEqual(self.disarm(data), (False, data))

    def test_a_snapshot_of_an_unknown_layout_is_refused(self):
        for data in (b"no timer here", recorder.WARP_TIMER + b"\0\0\0\2" + bytes(16)):
            with self.assertRaises(recorder.ToolError):
                self.disarm(data)

    def test_every_new_snapshot_goes_through_it(self):
        path = self.snapshot(self.HEAD + bytes(16))
        s = mock.Mock(dir="/d")
        with mock.patch("coal_gateway.vmfork.Qmp") as q:
            q.return_value.cmd.return_value = {"status": "completed"}
            sha = recorder.Session.take_snapshot(s, path)
        self.assertEqual(sha, recorder._sha(self.HEAD + b"\xff" * 16), "the hash is that of the file as it is kept")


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
