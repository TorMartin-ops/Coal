"""Write-back: diff against the manifest, then an explicit apply with every refusal."""
import base64
import json
import os
import shutil
import stat
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import quiet                                             # noqa: E402,F401
from coal_gateway import context                         # noqa: E402
from coal_gateway.errors import ToolError                # noqa: E402
from test_context import put                             # noqa: E402


class FakeGuest:
    """Stands in for the agent client: ctx.* ops succeed, fs.list / fs.read serve a directory as /ctx/<name>."""

    def __init__(self, tree):
        self.tree = tree
        self.reads = []

    def add_listener(self, f):
        pass

    def request(self, op, timeout=None, **kw):
        if op == "ctx.end":
            return {"root_id": kw["path"], "root": "/ctx/x"}
        if op.startswith("ctx.") or op == "fs.write":
            return {}
        p = os.path.join(self.tree, kw["path"][len("/ctx/x"):].lstrip("/"))
        if op == "fs.list":
            names = sorted(os.listdir(p))[kw.get("offset", 0):]
            out = []
            for n in names[:3]:                                          # small pages: the pager must be right
                st = os.lstat(os.path.join(p, n))
                t = "dir" if stat.S_ISDIR(st.st_mode) else "symlink" if stat.S_ISLNK(st.st_mode) else "file"
                out.append({"name": n, "type": t, "size": st.st_size, "mode": st.st_mode & 0o7777, "mtime": int(st.st_mtime)})
            return {"entries": out, "truncated": len(names) > 3}
        if op == "fs.read":
            self.reads.append(kw["path"])
            with open(p, "rb") as f:
                f.seek(kw["offset"])
                b = f.read(kw["limit"])
                eof = f.tell() >= os.fstat(f.fileno()).st_size
            return {"data": base64.b64encode(b).decode(), "eof": eof}
        raise AssertionError(op)


class WriteBack(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.mkdtemp(prefix="ctxw-")
        self.root = os.path.join(self.t, "proj")
        self.guest = os.path.join(self.t, "guest")
        put(self.root, "main.c", b"int main(void){return 0;}\n")
        put(self.root, "inc/util.h", b"#define X 1\n")
        put(self.root, "inc/more.h", b"#define Y 2\n")
        put(self.root, "big.bin", os.urandom(150000))
        put(self.root, "run.sh", b"#!/bin/sh\necho hi\n", 0o700)
        put(self.root, "gone.txt", b"delete me\n")
        for f in ("main.c", "inc/util.h", "inc/more.h", "big.bin", "run.sh", "gone.txt"):
            os.utime(os.path.join(self.root, f), (1700000000, 1700000000))
        shutil.copytree(self.root, self.guest)                           # copy2 keeps the mtimes: the guest's stubs
        self.client = FakeGuest(self.guest)
        self.mounts = context.ContextMounts(self.client, roots=[self.root], cas=os.path.join(self.t, "cas"))
        self.mounts.mount(self.root, "x")
        self.audit = os.path.join(self.t, "wb.jsonl")
        self.mounts.audit_path = self.audit

    def tearDown(self):
        self.mounts.close()
        shutil.rmtree(self.t, ignore_errors=True)

    def edit(self, rel, data):
        put(self.guest, rel, data)                                       # a guest write: new mtime

    def host(self, rel):
        with open(os.path.join(self.root, rel), "rb") as f:
            return f.read()

    def reviewed(self):
        d = self.mounts.diff("x")
        return d, d["diff_sha256"]

    def test_untouched_files_cost_nothing(self):
        d = self.mounts.diff("x")
        self.assertEqual(d["changes"], [])
        self.assertEqual(self.client.reads, [])                          # nothing was read: size and mtime match the manifest

    def test_diff_edit_add_delete(self):
        self.edit("main.c", b"int main(void){return 42;}\n")
        self.edit("inc/new.h", b"#define Z 3\n")
        os.unlink(os.path.join(self.guest, "gone.txt"))
        d, sha = self.reviewed()
        got = {c["path"]: c["status"] for c in d["changes"]}
        self.assertEqual(got, {"main.c": "modified", "inc/new.h": "added", "gone.txt": "deleted"})
        self.assertIn("-int main(void){return 0;}", d["diff"])
        self.assertIn("+int main(void){return 42;}", d["diff"])
        self.assertEqual(self.client.reads, ["/ctx/x/inc/new.h", "/ctx/x/main.c"])    # only the candidates were read
        self.assertEqual(sha, context.sha256_bytes(d["diff"].encode()))
        self.assertEqual(self.mounts.diff("x")["diff_sha256"], sha)       # the diff is a pure function of the two trees

    def test_identical_rewrite_is_not_a_change_and_binary_is_summarised(self):
        self.edit("main.c", self.host("main.c"))
        b = bytearray(self.host("big.bin"))
        b[70000] ^= 1
        self.edit("big.bin", bytes(b))
        d, _ = self.reviewed()
        self.assertEqual([c["path"] for c in d["changes"]], ["big.bin"])
        self.assertIn("Binary files a/big.bin and b/big.bin differ", d["diff"])

    def test_apply_matches_the_guest(self):
        self.edit("main.c", b"int main(void){return 42;}\n")
        self.edit("big.bin", os.urandom(90000))
        self.edit("inc/sub/new.h", b"#define Z 3\n")
        os.unlink(os.path.join(self.guest, "gone.txt"))
        d, sha = self.reviewed()
        rec = self.mounts.apply("x", sha, who="test")
        self.assertEqual(sorted(a["path"] for a in rec["applied"]), ["big.bin", "gone.txt", "inc/sub/new.h", "main.c"])
        for rel in ("main.c", "big.bin", "inc/sub/new.h"):
            with open(os.path.join(self.guest, rel), "rb") as f:
                self.assertEqual(self.host(rel), f.read(), rel)
        self.assertFalse(os.path.exists(os.path.join(self.root, "gone.txt")))
        self.assertEqual(os.stat(os.path.join(self.root, "run.sh")).st_mode & 0o777, 0o700)       # untouched
        self.assertEqual([n for n in os.listdir(self.root) if n.endswith(".tmp")], [])
        with open(self.audit) as f:
            line = json.loads(f.read().splitlines()[-1])
        self.assertEqual((line["who"], line["diff_sha256"], line["mount"]), ("test", sha, "x"))
        again = self.mounts.diff("x")                                    # what was applied is the new base: nothing left to write
        self.assertEqual(again["changes"], [])

    def test_apply_keeps_the_host_file_mode(self):
        before = os.stat(os.path.join(self.root, "run.sh")).st_mode & 0o777
        self.edit("run.sh", b"#!/bin/sh\necho changed\n")
        os.chmod(os.path.join(self.guest, "run.sh"), 0o644)
        _, sha = self.reviewed()
        self.mounts.apply("x", sha)
        self.assertEqual(os.stat(os.path.join(self.root, "run.sh")).st_mode & 0o777, before)
        self.assertEqual(self.host("run.sh"), b"#!/bin/sh\necho changed\n")

    def test_subset_of_paths(self):
        self.edit("main.c", b"A\n")
        self.edit("inc/util.h", b"B\n")
        _, sha = self.reviewed()
        self.mounts.apply("x", sha, paths=["main.c"])
        self.assertEqual(self.host("main.c"), b"A\n")
        self.assertEqual(self.host("inc/util.h"), b"#define X 1\n")
        with self.assertRaises(ToolError):
            self.mounts.apply("x", sha, paths=["nothere.c"])

    # --- refusals -------------------------------------------------------------------------------------------------

    def test_refuses_without_a_reviewed_diff(self):
        self.edit("main.c", b"A\n")
        with self.assertRaises(ToolError) as e:
            self.mounts.apply("x", "0" * 64)
        self.assertIn("call coal_context_diff", str(e.exception))
        self.mounts.diff("x")
        with self.assertRaises(ToolError) as e:
            self.mounts.apply("x", "0" * 64)
        self.assertIn("diff again", str(e.exception))
        self.assertEqual(self.host("main.c"), b"int main(void){return 0;}\n")

    def test_refuses_what_changed_on_the_host(self):
        self.edit("main.c", b"A\n")
        self.edit("inc/util.h", b"B\n")
        _, sha = self.reviewed()
        put(self.root, "main.c", b"someone else edited this\n")
        with self.assertRaises(ToolError) as e:
            self.mounts.apply("x", sha)
        self.assertIn("changed on host", str(e.exception))
        self.assertEqual(self.host("main.c"), b"someone else edited this\n")
        self.assertEqual(self.host("inc/util.h"), b"#define X 1\n")        # nothing was written, not even the other file

    def test_refuses_delete_of_a_changed_file_and_of_a_vanished_one(self):
        os.unlink(os.path.join(self.guest, "gone.txt"))
        os.unlink(os.path.join(self.guest, "inc/more.h"))
        _, sha = self.reviewed()
        put(self.root, "gone.txt", b"changed\n")
        with self.assertRaises(ToolError):
            self.mounts.apply("x", sha)
        os.unlink(os.path.join(self.root, "gone.txt"))
        with self.assertRaises(ToolError) as e:
            self.mounts.apply("x", sha)
        self.assertIn("gone", str(e.exception))

    def test_refuses_an_added_file_that_exists_on_the_host(self):
        self.edit("new.txt", b"mine\n")
        _, sha = self.reviewed()
        put(self.root, "new.txt", b"theirs\n")
        with self.assertRaises(ToolError) as e:
            self.mounts.apply("x", sha)
        self.assertIn("exists on host", str(e.exception))
        self.assertEqual(self.host("new.txt"), b"theirs\n")

    def test_never_writes_withheld_paths(self):
        for rel in (".env", "keys/server.pem", ".ssh/authorized_keys", "id_rsa", ".git/config"):
            self.edit(rel, b"secret\n")
        d, sha = self.reviewed()
        with self.assertRaises(ToolError) as e:
            self.mounts.apply("x", sha)
        self.assertIn("withheld", str(e.exception))
        for rel in (".env", "keys/server.pem", ".ssh/authorized_keys", "id_rsa", ".git/config"):
            self.assertFalse(os.path.exists(os.path.join(self.root, rel)), rel)

    def test_never_follows_a_symlink_out_of_the_root(self):
        outside = os.path.join(self.t, "outside")
        os.makedirs(outside)
        self.edit("link/pwn.txt", b"x\n")
        _, sha = self.reviewed()
        os.symlink(outside, os.path.join(self.root, "link"))               # the host swaps a directory for a symlink after the review
        with self.assertRaises(ToolError) as e:
            self.mounts.apply("x", sha)
        self.assertIn("symlink", str(e.exception))
        self.assertEqual(os.listdir(outside), [])
        # a file replaced by a symlink to something else is not overwritten either
        self.edit("main.c", b"A\n")
        _, sha = self.reviewed()
        target = os.path.join(outside, "victim")
        put(outside, "victim", b"keep\n")
        os.unlink(os.path.join(self.root, "main.c"))
        os.symlink(target, os.path.join(self.root, "main.c"))
        with self.assertRaises(ToolError):
            self.mounts.apply("x", sha, paths=["main.c"])
        with open(target, "rb") as f:
            self.assertEqual(f.read(), b"keep\n")

    def test_dotdot_and_absolute_paths_are_refused(self):
        from coal_gateway import context_write
        m = self.mounts.mounts["x"]
        for rel in ("../escape", "a/../../escape", "/etc/passwd", "a//b", ""):
            with self.assertRaises(ToolError, msg=rel):
                context_write._check_path(m, rel)

    def test_excluded_paths_are_not_written(self):
        self.mounts.close()
        self.mounts = context.ContextMounts(self.client, roots=[self.root], cas=os.path.join(self.t, "cas2"))
        self.mounts.mount(self.root, "x", exclude=["build"])
        self.edit("build/out.o", b"obj\n")
        d, sha = self.reviewed()
        with self.assertRaises(ToolError) as e:
            self.mounts.apply("x", sha)
        self.assertIn("excluded", str(e.exception))

    def test_unknown_mount(self):
        with self.assertRaises(ToolError):
            self.mounts.diff("nope")
        with self.assertRaises(ToolError):
            self.mounts.apply("nope", "0" * 64)


if __name__ == "__main__":
    unittest.main()
