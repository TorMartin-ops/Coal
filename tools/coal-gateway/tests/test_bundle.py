"""Replay bundles as input from somebody else: what a bundle may name, and which edits of it a replay reports. No QEMU."""
import json
import os
import shutil
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
from coal_gateway import recorder  # noqa: E402
from coal_gateway.errors import ToolError  # noqa: E402


class Dirs(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="coal-bundle-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        for n in ("kernel.bin", "disk.pristine.img"):
            self.put(n, b"")
        self.bundle = os.path.join(self.dir, "b")
        os.makedirs(os.path.join(self.bundle, "inputs"))

    def put(self, name, data):
        with open(os.path.join(self.dir, name), "wb") as f:
            f.write(data)


class GuestPaths(Dirs):
    """Guest paths and input files of a bundle reach debugfs and open(): both are refused before anything runs."""

    def refused(self, call, why):
        ran = mock.Mock(side_effect=AssertionError("a guest was started"))
        with mock.patch.object(recorder, "_qemu", return_value=mock.Mock(run_guest=ran, DEFAULT_SHIFT=6)), self.assertRaisesRegex(ToolError, why):
            call()

    def replay(self, **inp):
        empty = recorder.sha256_file(os.path.join(self.dir, "kernel.bin"))
        m = {"format": 1, "kind": "run", "command": "true", "result": {}, "kernel_sha256": empty, "disk_sha256": empty,
             "inputs": [dict({"path": "/cmd.sh", "file": "inputs/00.bin"}, **inp)]}
        with open(os.path.join(self.bundle, "manifest.json"), "w") as f:
            json.dump(m, f)
        self.put("b/inputs/00.bin", b"true")
        return lambda: recorder.replay(self.dir, self.bundle)

    def test_record_run(self):
        for path in ("/x\ndump /etc/passwd /tmp/y", "x", "/a/../b", "//cmd.sh", ""):
            self.refused(lambda p=path: recorder.record_run(self.dir, "true", {p: b""}, dest=self.dir), "refused guest path")
        self.refused(lambda: recorder.record_run(self.dir, "true", {"/cmd.sh": b"false"}, dest=self.dir), "is the command itself")

    def test_replay_of_a_bundle(self):
        self.refused(self.replay(path="/x\ndump /etc/passwd /tmp/y"), "refused guest path")
        self.refused(self.replay(path=7), "refused guest path")

    def test_an_input_is_a_file_of_the_bundle(self):
        os.symlink("/etc/passwd", os.path.join(self.bundle, "inputs", "link"))
        for name in ("/etc/passwd", "../manifest.json", "inputs/../manifest.json", "inputs/link", "inputs/none", "inputs/"):
            self.refused(self.replay(file=name), "inputs directory")


if __name__ == "__main__":
    unittest.main()
