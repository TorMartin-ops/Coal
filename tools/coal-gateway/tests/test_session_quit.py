"""A recorded session's QEMU must be given time to finish after "quit": its rr log is complete only when it has exited by itself."""
import os
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from coal_gateway import recorder  # noqa: E402


class Quit(unittest.TestCase):
    def test_quit_waits_for_qemu_to_exit_instead_of_killing_it(self):
        s = object.__new__(recorder.Session)
        s.dir = tempfile.mkdtemp(prefix="quit-test-")          # no QMP socket: the quit command itself fails, as it does when
        s.client = s.slot = None                               # QEMU closes the socket while quitting
        s.proc = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(1.0)"])
        s._quit(wait_s=20)
        s._abort()
        self.assertEqual(s.proc.returncode, 0, "the process was killed before it finished")


if __name__ == "__main__":
    unittest.main()
