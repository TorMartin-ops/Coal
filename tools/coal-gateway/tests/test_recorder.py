"""Recorder, the parts that need no QEMU: which disk a fresh guest starts from."""
import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from coal_gateway import recorder  # noqa: E402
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


if __name__ == "__main__":
    unittest.main()
