#!/usr/bin/env python3
"""agentd's file operations against links that another user could plant (host build of agentd on a pty).
Run: python3 tools/coal-mcp/tests/test_agentd_fs.py

fs.write must never write through a file that was there before it (the temporary file is new, made with O_EXCL and
O_NOFOLLOW, under a name nobody can guess), and fs.remove must never descend through a symbolic link.
"""
import base64
import json
import os
import shutil
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_agentd_fuzz import AgentdFuzz  # noqa: E402  (its setUpClass builds and starts agentd on a pty)


class AgentdFiles(AgentdFuzz):
    def setUp(self):
        self.d = tempfile.mkdtemp(prefix="agentd-fs-")

    def tearDown(self):
        shutil.rmtree(self.d, ignore_errors=True)

    def request(self, **msg):
        replies = self.feed(json.dumps(dict(id=1, **msg)).encode())
        answers = [r for r in replies if r.get("id") == 1]
        self.assertEqual(len(answers), 1, replies)
        return answers[0]

    def write(self, path, data, more=False):
        return self.request(op="fs.write", path=path, data=base64.b64encode(data).decode(), mode=0o644, more=more)

    def test_write_never_goes_through_a_planted_temporary_name(self):
        victim = os.path.join(self.d, "victim")
        with open(victim, "wb") as f:
            f.write(b"keep")
        target = os.path.join(self.d, "out.txt")
        os.symlink(victim, target + ".agentd-tmp")                      # the old fixed name
        r = self.write(target, b"new contents")
        self.assertTrue(r.get("ok"), r)
        with open(victim, "rb") as f:
            self.assertEqual(f.read(), b"keep")
        with open(target, "rb") as f:
            self.assertEqual(f.read(), b"new contents")
        self.assertEqual(sorted(os.listdir(self.d)), ["out.txt", "out.txt.agentd-tmp", "victim"])   # no temporary file left

    def test_chunked_write_commits_once(self):
        target = os.path.join(self.d, "big.bin")
        self.assertTrue(self.write(target, b"a" * 1000, more=True).get("ok"))
        self.assertFalse(os.path.exists(target))
        temps = [n for n in os.listdir(self.d) if n.startswith("big.bin.agentd-")]
        self.assertEqual(len(temps), 1, temps)
        self.assertRegex(temps[0], r"^big\.bin\.agentd-[0-9a-f]{16}$")
        self.assertTrue(self.write(target, b"b" * 10).get("ok"))
        with open(target, "rb") as f:
            self.assertEqual(f.read(), b"a" * 1000 + b"b" * 10)
        self.assertEqual(os.listdir(self.d), ["big.bin"])

    def test_remove_does_not_follow_links(self):
        outside = os.path.join(self.d, "outside")
        os.makedirs(os.path.join(outside, "sub"))
        for rel in ("keep.txt", "sub/keep2.txt"):
            with open(os.path.join(outside, rel), "w") as f:
                f.write("x")
        tree = os.path.join(self.d, "tree")
        os.makedirs(os.path.join(tree, "a", "b"))
        with open(os.path.join(tree, "a", "b", "f"), "w") as f:
            f.write("y")
        os.symlink(outside, os.path.join(tree, "a", "link"))           # a link to a directory inside the tree
        os.symlink(os.path.join(outside, "keep.txt"), os.path.join(tree, "filelink"))
        r = self.request(op="fs.remove", path=tree, recursive=True)
        self.assertTrue(r.get("ok"), r)
        self.assertFalse(os.path.lexists(tree))
        self.assertTrue(os.path.exists(os.path.join(outside, "keep.txt")))
        self.assertTrue(os.path.exists(os.path.join(outside, "sub", "keep2.txt")))

    def test_remove_of_a_link_removes_the_link(self):
        outside = os.path.join(self.d, "outside")
        os.makedirs(outside)
        open(os.path.join(outside, "keep.txt"), "w").close()
        link = os.path.join(self.d, "link")
        os.symlink(outside, link)
        r = self.request(op="fs.remove", path=link, recursive=True)
        self.assertTrue(r.get("ok"), r)
        self.assertFalse(os.path.lexists(link))
        self.assertTrue(os.path.exists(os.path.join(outside, "keep.txt")))


def load_tests(loader, tests, pattern):                                  # this file's tests only, not the inherited fuzz cases
    return unittest.TestSuite(AgentdFiles(n) for n in sorted(vars(AgentdFiles)) if n.startswith("test_"))

if __name__ == "__main__":
    unittest.main()
