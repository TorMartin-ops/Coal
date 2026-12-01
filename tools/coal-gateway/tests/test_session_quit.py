"""A recorded session's QEMU must be asked to quit over QMP and given time to finish: its rr log is complete only when it has
exited by itself. A stand-in for QEMU answers on a QMP socket and exits when it is told to quit."""
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from coal_gateway import recorder  # noqa: E402


class FakeQemu(threading.Thread):
    def __init__(self, path, proc):
        super().__init__(daemon=True)
        self.srv = socket.socket(socket.AF_UNIX)
        self.srv.bind(path)
        self.srv.listen(1)
        self.proc = proc
        self.commands = []

    def run(self):
        conn, _ = self.srv.accept()
        conn.sendall(b'{"QMP": {"version": {}, "capabilities": []}}\n')
        buf = b""
        while True:
            d = conn.recv(4096)
            if not d:
                return
            buf += d
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                cmd = json.loads(line)["execute"]
                self.commands.append(cmd)
                conn.sendall(b'{"return": {}}\n')
                if cmd == "quit":
                    self.proc.terminate()
                    conn.close()
                    self.srv.close()
                    return


class Quit(unittest.TestCase):
    def make(self, ignore_quit=False):
        s = object.__new__(recorder.Session)
        s.dir = tempfile.mkdtemp(prefix="quit-test-")
        s.client = s.slot = None
        s.proc = subprocess.Popen([sys.executable, "-c", "import signal, sys, time; signal.signal(signal.SIGTERM, lambda *a: sys.exit(0)); "
                                  "print('ready', flush=True); time.sleep(30)"], stdout=subprocess.PIPE)
        s.proc.stdout.readline()                               # the handler is installed
        fake = FakeQemu(os.path.join(s.dir, "qmp.sock"), s.proc)
        fake.start()
        return s, fake

    def test_quit_is_sent_and_qemu_is_given_time_to_exit(self):
        s, fake = self.make()
        note = s._quit(wait_s=20)
        s._abort()
        s.proc.stdout.close()
        self.assertIn("quit", fake.commands)
        self.assertEqual(s.proc.returncode, 0, "the process was killed before it finished")
        self.assertEqual(note, "")

    def test_a_quit_that_cannot_be_sent_is_reported(self):
        s = object.__new__(recorder.Session)
        s.dir = tempfile.mkdtemp(prefix="quit-test-")           # no QMP socket at all
        s.client = s.slot = None
        s.proc = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)"])
        note = s._quit(wait_s=1)
        s._abort()
        self.assertIn("quit attempt", note)
        self.assertIn("still running", note)


if __name__ == "__main__":
    import quiet
    quiet.main()
