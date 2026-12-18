"""COAL_PREBUILT: coal_boot uses the images in the build directory as they are, never runs CMake, and names a missing file."""
import os
import stat
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from coal_gateway import machine as machine_mod  # noqa: E402
from coal_gateway.errors import ToolError  # noqa: E402
from coal_gateway.machine import Machine, prebuilt  # noqa: E402


class Prebuilt(unittest.TestCase):
    def setUp(self):
        self.build = tempfile.mkdtemp(prefix="coal-prebuilt-")
        self.bin = tempfile.mkdtemp(prefix="coal-prebuilt-bin-")
        self.cmake_ran = os.path.join(self.bin, "cmake-ran")
        self.script("cmake", "#!/bin/sh\ntouch %s\nexit 1\n" % self.cmake_ran)       # any use of CMake leaves a mark
        self.script("qemu-system-x86_64", "#!/bin/sh\necho stub qemu >&2\nexit 3\n")  # reached only when the images passed
        env = dict(os.environ, COAL_PREBUILT="1", COAL_BUILD_DIR=self.build, PATH=self.bin + os.pathsep + os.environ["PATH"])
        env.pop("COAL_VIRTIO", None)
        free = type("NoSlot", (), {"release": staticmethod(lambda: None)})()
        for patch in (mock.patch.dict(os.environ, env, clear=True),
                      mock.patch.object(machine_mod.slots, "acquire", lambda label="": free)):   # the stub QEMU needs no slot
            patch.start()
            self.addCleanup(patch.stop)

    def script(self, name, text):
        path = os.path.join(self.bin, name)
        with open(path, "w") as f:
            f.write(text)
        os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR)

    def image(self, name):
        with open(os.path.join(self.build, name), "wb") as f:
            f.write(b"\0" * 512)

    def boot_error(self, m, **kw):
        with self.assertRaises(ToolError) as e:
            m.boot(timeout=5, **kw)
        return str(e.exception)

    def test_switch_values(self):
        for value, on in (("1", True), ("yes", True), ("0", False), ("", False)):
            with mock.patch.dict(os.environ, {"COAL_PREBUILT": value}):
                self.assertEqual(prebuilt(), on, value)
        with mock.patch.dict(os.environ):
            del os.environ["COAL_PREBUILT"]
            self.assertFalse(prebuilt())

    def test_missing_kernel_is_named_and_nothing_is_built(self):
        self.image("disk.img")
        msg = self.boot_error(Machine())
        self.assertIn("COAL_PREBUILT", msg)
        self.assertIn(os.path.join(self.build, "kernel.bin"), msg)
        self.assertNotIn("disk.img,", msg)
        self.assertNotIn(os.path.join(self.build, "disk.img") + ".", msg.split("Copy")[0])
        self.assertFalse(os.path.exists(self.cmake_ran))

    def test_missing_disk_is_named(self):
        self.image("kernel.bin")
        msg = self.boot_error(Machine())
        self.assertIn(os.path.join(self.build, "disk.img"), msg.split("Copy")[0])
        self.assertNotIn(os.path.join(self.build, "kernel.bin"), msg.split("Copy")[0])

    def test_both_missing_are_both_named(self):
        head = self.boot_error(Machine()).split("Copy")[0]
        self.assertIn("kernel.bin", head)
        self.assertIn("disk.img", head)

    def test_without_virtio_the_iso_is_the_kernel(self):
        self.image("kernel.bin")
        self.image("disk.img")
        head = self.boot_error(Machine(virtio="")).split("Copy")[0]
        self.assertIn(os.path.join(self.build, "kernel.iso"), head)

    def test_complete_images_boot_without_cmake(self):
        self.image("kernel.bin")
        self.image("disk.img")
        m = Machine()
        msg = self.boot_error(m)                         # the stub QEMU exits: the boot got as far as starting it
        m.shutdown()
        self.assertIn("QEMU exited during boot", msg)
        self.assertIn("stub qemu", msg)
        self.assertFalse(os.path.exists(self.cmake_ran))

    def test_rebuild_is_refused(self):
        self.image("kernel.bin")
        self.image("disk.img")
        msg = self.boot_error(Machine(), rebuild=True)
        self.assertIn("builds nothing", msg)
        with self.assertRaises(ToolError):
            Machine().build()
        self.assertFalse(os.path.exists(self.cmake_ran))

    def test_reset_keeps_the_disk_image(self):
        self.image("kernel.bin")
        self.image("disk.img")
        with self.assertRaises(ToolError) as e:
            Machine().restore(None)                      # coal_reset would delete disk.img and rebuild it
        self.assertIn("COAL_PREBUILT", str(e.exception))
        self.assertTrue(os.path.exists(os.path.join(self.build, "disk.img")))

    def test_without_the_switch_a_missing_image_means_build(self):
        with mock.patch.dict(os.environ, {"COAL_PREBUILT": "0"}):
            msg = self.boot_error(Machine())
        self.assertIn("build failed", msg)
        self.assertTrue(os.path.exists(self.cmake_ran))


if __name__ == "__main__":
    unittest.main()
