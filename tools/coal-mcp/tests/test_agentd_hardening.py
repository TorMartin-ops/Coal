#!/usr/bin/env python3
"""What another user in the guest could get from agentd (host build of agentd on a pty).
Run: python3 tools/coal-mcp/tests/test_agentd_hardening.py

- Commands get descriptors 0-2 and nothing else of agentd's, even a descriptor agentd inherited without close-on-exec.
- Command output that agentd keeps (exec spill files, job output) is readable by its owner only.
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


def load_tests(loader, tests, pattern):                                  # this file's tests only, not the inherited fuzz cases
    return unittest.TestSuite(AgentdHardening(n) for n in sorted(vars(AgentdHardening)) if n.startswith("test_"))


if __name__ == "__main__":
    unittest.main()
