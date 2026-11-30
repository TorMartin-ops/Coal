"""vmfork host-side helpers that need no QEMU: the sweep of abandoned work directories."""
import os
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from coal_gateway import vmfork  # noqa: E402


class Sweep(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp(prefix="vmfork-test-")

    def tearDown(self):
        subprocess.run(["rm", "-rf", self.root])

    @staticmethod
    def write(path, text):
        with open(path, "w") as f:
            f.write(text)

    def make(self, name, owner=None, age=0):
        d = os.path.join(self.root, name)
        os.mkdir(d)
        self.write(os.path.join(d, "ram"), "x")
        if owner is not None:
            self.write(os.path.join(d, vmfork.OWNER), owner)
        if age:
            t = time.time() - age
            os.utime(d, (t, t))
        return d

    def test_directory_of_a_dead_gateway_is_removed_and_a_live_one_kept(self):
        p = subprocess.Popen(["sleep", "0"])
        p.wait()
        dead = self.make("coal-mcp-dead", "%d %s\n" % (p.pid, "1"))
        live = self.make("coal-mcp-live", "%d %s\n" % (os.getpid(), vmfork._starttime(os.getpid())))
        reused = self.make("coal-fork1-reused", "%d %s\n" % (os.getpid(), "1"))      # same pid, different process
        other = self.make("unrelated", "1 1\n")
        self.assertEqual(vmfork.sweep_stale(self.root), 2)
        self.assertFalse(os.path.exists(dead))
        self.assertFalse(os.path.exists(reused))
        self.assertTrue(os.path.exists(live))
        self.assertTrue(os.path.exists(other))

    def test_a_directory_without_a_stamp_gets_ten_minutes(self):
        fresh = self.make("coal-mcp-fresh")
        old = self.make("coal-mcp-old", age=3600)
        self.assertEqual(vmfork.sweep_stale(self.root), 1)
        self.assertTrue(os.path.exists(fresh))
        self.assertFalse(os.path.exists(old))

    def test_a_qemu_left_running_from_it_is_killed(self):
        d = self.make("coal-fork2-orphan", "999999999 1\n")
        p = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(300)", d])    # the work directory is in its command line
        self.write(os.path.join(d, "qemu.pid"), "%d\n" % p.pid)
        end = time.monotonic() + 10
        while time.monotonic() < end:
            with open("/proc/%d/cmdline" % p.pid, "rb") as f:
                if d.encode() in f.read():
                    break
            time.sleep(0.01)                                      # until the new process has exec'd
        self.assertEqual(vmfork.sweep_stale(self.root), 1)
        self.assertEqual(p.wait(timeout=5), -9)

    def test_a_pid_that_is_not_ours_is_not_killed(self):
        d = self.make("coal-fork3-stale", "999999999 1\n")
        p = subprocess.Popen(["sleep", "300"])                   # unrelated: no work directory in its command line
        self.write(os.path.join(d, "qemu.pid"), "%d\n" % p.pid)
        vmfork.sweep_stale(self.root)
        self.assertIsNone(p.poll())
        p.kill()
        p.wait()


if __name__ == "__main__":
    unittest.main()
