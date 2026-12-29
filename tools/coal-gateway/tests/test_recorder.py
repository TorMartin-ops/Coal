"""Recorder, the parts that need no QEMU: which disk a fresh guest starts from, and who can read what it writes."""
import hashlib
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


class Inputs(unittest.TestCase):
    def test_a_bundle_names_only_its_own_files_as_recorded(self):
        d = tempfile.mkdtemp(prefix="coal-recorder-")
        self.addCleanup(shutil.rmtree, d, True)
        os.mkdir(os.path.join(d, "inputs"))
        with open(os.path.join(d, "inputs", "00.bin"), "wb") as f:
            f.write(b"echo hi")
        os.symlink("00.bin", os.path.join(d, "inputs", "01.bin"))
        for n in ("kernel.bin", "disk.pristine.img"):
            open(os.path.join(d, n), "w").close()
        empty, sha = hashlib.sha256(b"").hexdigest(), hashlib.sha256(b"echo hi").hexdigest()
        ran = mock.Mock(side_effect=KeyError("replayed"))
        for name, digest, error, why in (("inputs/00.bin", sha, KeyError, "replayed"), ("inputs/00.bin", empty, ToolError, "recorded with"),
                                         ("/etc/hostname", sha, ToolError, "outside itself"), ("inputs/../../x", sha, ToolError, "outside itself"),
                                         ("inputs/01.bin", sha, ToolError, "cannot read")):
            recorder._write(d, {"format": 1, "kind": "run", "seed": 1, "memory_mb": 1, "budget_s": 1, "result": {}, "kernel_sha256": empty,
                                "disk_sha256": empty, "inputs": [{"path": "/cmd.sh", "file": name, "sha256": digest}]})
            with self.subTest(name=name), mock.patch.object(recorder, "_qemu", lambda: mock.Mock(run_guest=ran)), \
                    self.assertRaisesRegex(error, why):
                recorder.replay(d, d)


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

    def test_context_cache(self):
        os.mkdir(os.path.join(self.dir, "old"), 0o755)
        for name in ("new", "old"):
            context.Mount("x", self.dir, {"entries": []}, os.path.join(self.dir, name))
            self.assertEqual(self.mode(name), "0o700")


if __name__ == "__main__":
    unittest.main()
