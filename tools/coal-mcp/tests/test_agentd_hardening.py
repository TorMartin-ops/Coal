#!/usr/bin/env python3
"""What another user in the guest could get from agentd (host build of agentd on a pty).
Run: python3 tools/coal-mcp/tests/test_agentd_hardening.py

- Commands get descriptors 0-2 and nothing else of agentd's, even a descriptor agentd inherited without close-on-exec.
- Command output that agentd keeps (exec spill files, job output) is readable by its owner only.
- fs.read and fs.hash refuse a FIFO at once instead of waiting for a writer.
- fs.write with append:true refuses a symbolic link at the path.
"""
import base64
import json
import os
import pty
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import tty
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_agentd_fuzz import AGENTD_BUILD, AgentdFuzz, frame  # noqa: E402


class AgentdHardening(AgentdFuzz):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="coal-hard-")
        binary = os.path.join(cls.tmp, "agentd")
        if subprocess.call(["sh", AGENTD_BUILD, binary], stderr=subprocess.DEVNULL) != 0:
            raise unittest.SkipTest("cannot build the host agentd on this host")
        cls.master, slave = pty.openpty()
        tty.setraw(cls.master)
        cls.leak_r, cls.leak_w = os.pipe()                          # agentd inherits these without close-on-exec
        os.set_inheritable(cls.leak_w, True)
        cls.spill = os.path.join(cls.tmp, "spill")
        cls.proc = subprocess.Popen([binary, os.ttyname(slave), cls.spill], pass_fds=(cls.leak_w,))
        os.close(cls.leak_w)
        cls.buf = b""
        cls.read_frame(cls)                                         # the hello event

    @classmethod
    def tearDownClass(cls):
        os.close(cls.leak_r)
        super().tearDownClass()

    def setUp(self):
        self.d = tempfile.mkdtemp(prefix="agentd-hard-")

    def tearDown(self):
        shutil.rmtree(self.d, ignore_errors=True)

    def request(self, timeout=30, **msg):
        """Sends one request and waits for its own reply (exec answers after the command ends)."""
        self.send(frame(json.dumps(dict(id=7, **msg)).encode()))
        deadline = time.time() + timeout
        while True:
            msg = json.loads(self.read_frame(max(1, deadline - time.time())).decode("utf-8"))
            if msg.get("id") == 7:
                return msg

    def test_commands_get_only_0_1_2(self):
        r = self.request(op="exec", cmd="ls /proc/$$/fd")
        self.assertTrue(r.get("ok"), r)
        self.assertEqual(r["stdout"]["text"].split(), ["0", "1", "2"])
        r = self.request(op="spawn", cmd="ls /proc/$$/fd")
        self.assertTrue(r.get("ok"), r)
        self.event("job.exit")
        with open(os.path.join(self.spill, "j%d.stdout" % r["job_id"])) as f:
            self.assertEqual(f.read().split(), ["0", "1", "2"])

    def test_kept_output_is_private(self):
        self.assertEqual(stat.S_IMODE(os.stat(self.spill).st_mode), 0o700)
        r = self.request(op="exec", cmd="seq 1 5000")
        self.assertTrue(r.get("ok"), r)
        self.assertIn("path", r["stdout"])
        self.assertEqual(stat.S_IMODE(os.stat(r["stdout"]["path"]).st_mode), 0o600)
        r = self.request(op="spawn", cmd="echo job")
        self.assertTrue(r.get("ok"), r)
        self.event("job.exit")
        for s in ("stdout", "stderr"):
            self.assertEqual(stat.S_IMODE(os.stat(os.path.join(self.spill, "j%d.%s" % (r["job_id"], s))).st_mode), 0o600)

    def test_fifo_is_refused_without_waiting(self):
        fifo = os.path.join(self.d, "fifo")
        os.mkfifo(fifo)
        for op in ("fs.read", "fs.hash"):
            t0 = time.time()
            r = self.request(op=op, path=fifo, timeout=10)
            self.assertFalse(r.get("ok"), r)
            self.assertLess(time.time() - t0, 5)
        regular = os.path.join(self.d, "f")
        with open(regular, "wb") as f:
            f.write(b"data")
        r = self.request(op="fs.read", path=regular)
        self.assertEqual(base64.b64decode(r["data"]), b"data")
        os.symlink(regular, os.path.join(self.d, "link"))            # fs.read still follows links to regular files
        r = self.request(op="fs.read", path=os.path.join(self.d, "link"))
        self.assertEqual(base64.b64decode(r["data"]), b"data")

    def test_append_does_not_follow_a_link(self):
        victim = os.path.join(self.d, "victim")
        with open(victim, "wb") as f:
            f.write(b"keep")
        link = os.path.join(self.d, "log.txt")
        os.symlink(victim, link)
        r = self.request(op="fs.write", path=link, data=base64.b64encode(b"more").decode(), mode=0o644, append=True)
        self.assertFalse(r.get("ok"), r)
        with open(victim, "rb") as f:
            self.assertEqual(f.read(), b"keep")
        plain = os.path.join(self.d, "plain.txt")
        for chunk in (b"a", b"b"):
            r = self.request(op="fs.write", path=plain, data=base64.b64encode(chunk).decode(), mode=0o644, append=True)
            self.assertTrue(r.get("ok"), r)
        with open(plain, "rb") as f:
            self.assertEqual(f.read(), b"ab")


def load_tests(loader, tests, pattern):                                  # this file's tests only, not the inherited fuzz cases
    return unittest.TestSuite(AgentdHardening(n) for n in sorted(vars(AgentdHardening)) if n.startswith("test_"))


if __name__ == "__main__":
    unittest.main()
