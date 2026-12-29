"""Recorder, the parts that need no QEMU: which disk a fresh guest starts from, and who can read what it writes."""
import os
import shutil
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from coal_gateway import context, recorder  # noqa: E402
from coal_gateway.errors import ToolError  # noqa: E402


class Images(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="coal-recorder-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        for n in ("kernel.bin", "disk.img"):
            open(os.path.join(self.dir, n), "w").close()

    def test_the_disk_a_vm_wrote_to_is_not_a_fresh_one(self):
        with self.assertRaisesRegex(ToolError, r"no disk\.pristine\.img .*coal_build"):
            recorder._images(self.dir)

    def test_the_pristine_disk_is_used(self):
        pristine = os.path.join(self.dir, "disk.pristine.img")
        open(pristine, "w").close()
        self.assertEqual(recorder._images(self.dir), (os.path.join(self.dir, "kernel.bin"), pristine))


class Private(unittest.TestCase):
    """Bundles hold commands, output and uploaded files; the context cache holds copies of host files."""

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="coal-recorder-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        self.addCleanup(os.umask, os.umask(0))
        for n in ("kernel.bin", "disk.pristine.img"):
            open(os.path.join(self.dir, n), "w").close()

    def mode(self, *path):
        return oct(os.stat(os.path.join(self.dir, *path)).st_mode & 0o777)

    def test_bundles(self):
        qemu = mock.Mock(DEFAULT_SHIFT=6)
        qemu.run_guest.side_effect = KeyError("no guest here")
        with mock.patch.object(recorder, "_qemu", lambda: qemu):
            with self.assertRaises(KeyError):
                recorder.record_run(self.dir, "true", dest=os.path.join(self.dir, "runs"))
            s = recorder.Session(self.dir, dest=os.path.join(self.dir, "sessions"))
        run, = os.listdir(os.path.join(self.dir, "runs"))
        self.assertEqual([self.mode("runs"), self.mode("runs", run), self.mode("sessions"), self.mode(s.dir)], ["0o700"] * 4)

    def test_qemu_does_not_get_the_gateways_secrets(self):
        """Of a recording and of a session's replay (the test kit starts the QEMU of a single command, with a list of its own)."""
        qemu = mock.Mock(DEFAULT_SHIFT=6, RTC="r", qemu_binary=lambda: "q")
        with mock.patch.object(recorder, "_qemu", lambda: qemu), mock.patch.object(recorder.subprocess, "Popen", side_effect=KeyError("no QEMU here")) as popen, \
                mock.patch.dict(os.environ, CANARY_API_KEY="1", COAL_TESTKIT_SLOT_HELD="0"):
            for start in (recorder.Session(self.dir, dest=os.path.join(self.dir, "sessions")).start, lambda: recorder._replay_once(["q"], self.dir, None)):
                with self.assertRaises(KeyError):
                    start()
                env = popen.call_args.kwargs.get("env")
                self.assertIsNotNone(env, "all of ours")
                self.assertNotIn("CANARY_API_KEY", env)

    def test_context_cache(self):
        os.mkdir(os.path.join(self.dir, "old"), 0o755)
        for name in ("new", "old"):
            context.Mount("x", self.dir, {"entries": []}, os.path.join(self.dir, name))
            self.assertEqual(self.mode(name), "0o700")


if __name__ == "__main__":
    unittest.main()
