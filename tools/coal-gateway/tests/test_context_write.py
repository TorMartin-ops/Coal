"""Write-back: diff against the manifest, then an explicit apply with every refusal."""
import base64
import json
import os
import shutil
import stat
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import quiet                                             # noqa: E402,F401
from coal_gateway import context                         # noqa: E402
from coal_gateway.errors import AgentError, ToolError                # noqa: E402
from test_context import put                             # noqa: E402


class FakeGuest:
    """Stands in for the agent client: ctx.* ops succeed, fs.list / fs.read serve a directory as /ctx/<name>."""

    def __init__(self, tree):
        self.tree = tree
        self.reads = []
        self.hashed = []
        self.stubs = set()                                               # paths that are lazy stubs nobody has opened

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
                rel = os.path.relpath(os.path.join(p, n), self.tree)
                out.append({"name": n, "type": t, "size": st.st_size, "mode": st.st_mode & 0o7777, "mtime": int(st.st_mtime),
                            "blocks": 0 if rel in self.stubs else 8})
            return {"entries": out, "truncated": len(names) > 3}
        if op == "fs.hash":
            import hashlib
            with open(p, "rb") as f:
                data = f.read()
            self.hashed.append(kw["path"])
            ch = [hashlib.sha256(data[i:i + 65536]).hexdigest() for i in range(0, len(data), 65536)]
            return {"chunks": ch[kw.get("offset", 0):][:2], "more": len(ch) > kw.get("offset", 0) + 2}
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
        self.client.stubs = {"main.c", "inc/util.h", "inc/more.h", "big.bin", "run.sh", "gone.txt"}
        d = self.mounts.diff("x")
        self.assertEqual(d["changes"], [])
        self.assertEqual((self.client.reads, self.client.hashed), ([], []))     # stubs nobody opened: nothing hashed, nothing read

    def test_decided_by_content_not_by_mtime(self):
        # the same size, the mtime put back: only the content differs
        with open(os.path.join(self.guest, "main.c"), "r+b") as f:
            f.write(b"int main(void){return 7;}\n")
        os.utime(os.path.join(self.guest, "main.c"), (1700000000, 1700000000))
        self.assertEqual(os.stat(os.path.join(self.guest, "main.c")).st_size, os.stat(os.path.join(self.root, "main.c")).st_size)
        d, sha = self.reviewed()
        self.assertEqual([(c["path"], c["status"]) for c in d["changes"]], [("main.c", "modified")])
        self.assertIn("+int main(void){return 7;}", d["diff"])
        self.mounts.apply("x", sha)
        self.assertEqual(self.host("main.c"), b"int main(void){return 7;}\n")

    def test_opened_but_unchanged_files_are_hashed_not_read(self):
        d = self.mounts.diff("x")                                        # every file counts as materialised here
        self.assertEqual(d["changes"], [])
        self.assertEqual(self.client.reads, [])
        self.assertEqual(len(self.client.hashed), 7)           # big.bin takes two pages of two chunks here

    def test_diff_edit_add_delete(self):
        self.edit("main.c", b"int main(void){return 42;}\n")
        self.edit("inc/new.h", b"#define Z 3\n")
        os.unlink(os.path.join(self.guest, "gone.txt"))
        d, sha = self.reviewed()
        got = {c["path"]: c["status"] for c in d["changes"]}
        self.assertEqual(got, {"main.c": "modified", "inc/new.h": "added", "gone.txt": "deleted"})
        self.assertIn("-int main(void){return 0;}", d["diff"])
        self.assertIn("+int main(void){return 42;}", d["diff"])
        self.assertEqual(self.client.reads, ["/ctx/x/inc/new.h", "/ctx/x/main.c"])    # only files whose hashes differ were read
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

    def test_names_that_forge_the_diff_or_alias_git_are_left_in_the_guest(self):
        from coal_gateway import context_write
        bad = ("a\n+++ b\\main.c", "esc\x1b[2K", "rtl\u202egnp.exe", "GIT~1/x", ".git./hooks/x", ".git /x", "main.c.", ".g\u200cit/config", "\ufeff.git/x", ".en\u200dv")
        for rel in bad:
            self.edit(rel, b"x\n")
        self.edit("caf\u00e9 \u65e5\u672c.txt", b"fine\n")
        persian = "\u0645\u06cc\u200c\u0631\u0648\u062f.txt"                                   # a word that is spelled with U+200C
        self.edit(persian, b"fine\n")
        d, sha = self.reviewed()
        self.assertEqual([c["path"] for c in d["changes"]], ["caf\u00e9 \u65e5\u672c.txt", persian])
        for rel in bad:
            self.assertTrue(any(repr(rel) in u for u in d["unsupported"]), rel)
            with self.assertRaises(ToolError, msg=rel):
                context_write._check_path(self.mounts.mounts["x"], rel)
        self.assertNotRegex("; ".join(d["unsupported"]) + d["diff"], "[\x1b\u202e]")
        self.mounts.apply("x", sha)

    def test_excluded_paths_are_not_written(self):
        self.mounts.close()
        self.mounts = context.ContextMounts(self.client, roots=[self.root], cas=os.path.join(self.t, "cas2"))
        self.mounts.mount(self.root, "x", exclude=["build"])
        self.edit("build/out.o", b"obj\n")
        d, sha = self.reviewed()
        with self.assertRaises(ToolError) as e:
            self.mounts.apply("x", sha)
        self.assertIn("excluded", str(e.exception))

    # --- the last window, backups, identity ---------------------------------------------------------------------

    def test_backup_is_a_hard_link_of_the_replaced_file_and_the_audit_names_it(self):
        old = self.host("main.c")
        ino = os.stat(os.path.join(self.root, "main.c")).st_ino
        self.edit("main.c", b"A\n")
        os.unlink(os.path.join(self.guest, "gone.txt"))
        _, sha = self.reviewed()
        rec = self.mounts.apply("x", sha, who="Client 1.2, run r1")
        bk = {a["path"]: a for a in rec["applied"]}
        self.assertEqual(bk["main.c"]["backup"], "main.c.coal-orig")
        with open(os.path.join(self.root, "main.c.coal-orig"), "rb") as f:
            self.assertEqual(f.read(), old)
        self.assertEqual(os.stat(os.path.join(self.root, "main.c.coal-orig")).st_ino, ino)        # the very file that was replaced
        self.assertEqual(bk["main.c"]["replaced"]["ino"], ino)
        self.assertEqual(bk["main.c"]["replaced_sha256"], context.sha256_bytes(old))
        with open(os.path.join(self.root, "gone.txt.coal-orig"), "rb") as f:                        # a delete keeps its file too
            self.assertEqual(f.read(), b"delete me\n")
        self.assertEqual(rec["who"], "Client 1.2, run r1")
        # a second apply of the same path does not overwrite the first backup
        self.edit("main.c", b"B\n")
        _, sha = self.reviewed()
        rec = self.mounts.apply("x", sha)
        self.assertEqual(rec["applied"][0]["backup"], "main.c.coal-orig.1")

    def test_backup_can_be_turned_off(self):
        self.edit("main.c", b"A\n")
        _, sha = self.reviewed()
        rec = self.mounts.apply("x", sha, backup=False)
        self.assertIsNone(rec["applied"][0]["backup"])
        self.assertFalse(os.path.exists(os.path.join(self.root, "main.c.coal-orig")))

    def test_a_write_inside_the_apply_is_caught(self):
        from coal_gateway import context_write
        self.edit("main.c", b"A\n")
        self.edit("inc/util.h", b"B\n")
        _, sha = self.reviewed()
        real = context_write._write_tmp
        hits = []

        def racing(dfd, fname, data, mode):                               # a host writer strikes after the hash check, before the rename
            if fname == "main.c" and not hits:
                hits.append(1)
                with open(os.path.join(self.root, "main.c"), "ab") as f:
                    f.write(b"// somebody else\n")
            return real(dfd, fname, data, mode)
        context_write._write_tmp = racing
        try:
            with self.assertRaises(ToolError) as e:
                self.mounts.apply("x", sha)
        finally:
            context_write._write_tmp = real
        self.assertIn("while it was being applied", str(e.exception))
        self.assertEqual(self.host("main.c"), b"int main(void){return 0;}\n// somebody else\n")     # their write stands
        self.assertEqual([n for n in os.listdir(self.root) if "main.c." in n or n.endswith(".tmp")], [])   # no temp, no backup left behind
        self.assertEqual(self.host("inc/util.h"), b"B\n")                                          # the file before it was applied, and the error says so
        self.assertIn("applied before that: inc/util.h", str(e.exception))
        self.assertEqual(json.loads(open(self.audit).read().splitlines()[-1])["stopped"][:7], "refused")

    def test_two_copies_apply_one_after_the_other(self):
        from coal_gateway import context_write
        copy = self.mounts.for_copy(FakeGuest(os.path.join(self.t, "guest2")), self.mounts.frozen())
        self.addCleanup(copy.close)
        shutil.copytree(self.guest, copy.client.tree)
        for tree, names in ((self.guest, ("a1", "a2")), (copy.client.tree, ("b1", "b2"))):
            for n in names:
                put(tree, n, b"the same text\n")
        real, inside, seen = context_write._write_tmp, [], []

        def slow(dfd, fname, data, mode):
            inside.append(fname)
            time.sleep(0.05)
            seen.append(list(inside))
            inside.remove(fname)
            return real(dfd, fname, data, mode)
        threads = [threading.Thread(target=m.apply, args=("x", m.diff("x")["diff_sha256"])) for m in (self.mounts, copy)]
        with mock.patch.object(context_write, "_write_tmp", slow):
            for t in threads:
                t.start()
            for t in threads:
                t.join()
        self.assertIn(["".join(x[0][0] for x in seen)], (["aabb"], ["bbaa"]), seen)
        self.assertEqual([len(x) for x in seen], [1] * 4, seen)
        self.assertEqual([self.host(n) for n in ("a1", "a2", "b1", "b2")], [b"the same text\n"] * 4)

    def test_a_chunk_that_two_store_at_once(self):
        """Another gateway uses the same cache."""
        mount = self.mounts.mounts["x"]
        data = b"chunk"
        sha = context.sha256_bytes(data)
        real, again = os.replace, []

        def replace(src, dst, **kw):
            if not again:
                again.append(1)
                mount.store(sha, data)                                   # it stores the same one, start to end, before our rename
            real(src, dst, **kw)
        with mock.patch.object(os, "replace", replace):
            mount.store(sha, data)
        self.assertEqual(os.listdir(os.path.dirname(mount._cas_path(sha))), [sha])

    def test_an_error_of_the_host_leaves_a_record_of_what_was_written(self):
        from coal_gateway import context_write
        self.edit("inc/util.h", b"B\n")
        self.edit("main.c", b"A\n")
        _, sha = self.reviewed()
        real = context_write._write_tmp

        def full(dfd, fname, data, mode):
            if fname == "main.c":
                raise OSError(28, "No space left on device")
            return real(dfd, fname, data, mode)
        with mock.patch.object(context_write, "_write_tmp", full), self.assertRaisesRegex(ToolError, "No space left.*applied before that: inc/util.h"):
            self.mounts.apply("x", sha)
        with open(self.audit) as f:
            rec = json.loads(f.read().splitlines()[-1])
        self.assertEqual(([a["path"] for a in rec["applied"]], self.host("inc/util.h")), (["inc/util.h"], b"B\n"))

    def test_the_cache_is_filled_before_the_host_file_is_written(self):
        self.edit("main.c", b"A\n")
        _, sha = self.reviewed()
        with mock.patch.object(context.Mount, "store", side_effect=OSError(28, "No space left on device")), self.assertRaises(ToolError):
            self.mounts.apply("x", sha)
        self.assertEqual(self.host("main.c"), b"int main(void){return 0;}\n")

    def test_a_new_file_is_created_exclusively(self):
        from coal_gateway import context_write
        self.edit("new.txt", b"mine\n")
        _, sha = self.reviewed()
        real = context_write._write_tmp

        def racing(dfd, fname, data, mode):                               # somebody creates the path after the check
            tmp = real(dfd, fname, data, mode)
            put(self.root, "new.txt", b"theirs\n")
            return tmp
        context_write._write_tmp = racing
        try:
            with self.assertRaises(ToolError) as e:
                self.mounts.apply("x", sha)
        finally:
            context_write._write_tmp = real
        self.assertIn("exists on host", str(e.exception))
        self.assertEqual(self.host("new.txt"), b"theirs\n")
        self.assertEqual([n for n in os.listdir(self.root) if n.endswith(".tmp")], [])

    def test_client_name_for_the_audit_record(self):
        from coal_gateway.mcp import _client_name
        self.assertEqual(_client_name({"name": "claude-code", "version": "2.1"}), "claude-code 2.1")
        self.assertEqual(_client_name({"name": "x"}), "x")
        self.assertIsNone(_client_name(None))
        self.assertIsNone(_client_name({"name": 5}))

    def test_git_directories_are_never_written_back(self):
        os.makedirs(os.path.join(self.root, ".git"))                     # the host repository exists, so the hook path is new
        for rel in (".git/hooks/pre-commit", "sub/.git/hooks/post-checkout", "sub/.GIT/info/attributes"):
            self.edit(rel, b"#!/bin/sh\necho owned\n")
            os.chmod(os.path.join(self.guest, rel), 0o755)
        self.edit("main.c", b"int main(void){return 3;}\n")
        d, sha = self.reviewed()
        self.assertEqual([c["path"] for c in d["changes"]], ["main.c"])   # the diff leaves repository state out
        self.assertTrue(any(".git" in u for u in d["unsupported"]))
        self.mounts.apply("x", sha)
        for rel in (".git/hooks/pre-commit", "sub/.git/hooks/post-checkout", "sub/.GIT/info/attributes"):
            self.assertFalse(os.path.exists(os.path.join(self.root, rel)), rel)
        self.mounts.pending["x"]["changes"][".git/hooks/pre-commit"] = {"status": "added", "data": b"x", "mode": 0o755, "old": None}
        with self.assertRaises(ToolError) as e:                          # and apply refuses one even if it got into a diff
            self.mounts.apply("x", sha, paths=[".git/hooks/pre-commit"])
        self.assertIn(".git", str(e.exception))
        self.assertFalse(os.path.exists(os.path.join(self.root, ".git/hooks/pre-commit")))

    def test_new_files_are_not_executable_unless_allowed(self):
        for rel in ("tools/a.sh", "tools/b.sh"):
            self.edit(rel, b"#!/bin/sh\necho hi\n")
            os.chmod(os.path.join(self.guest, rel), 0o755)
        d, sha = self.reviewed()
        self.assertEqual({c["path"]: c["executable"] for c in d["changes"]}, {"tools/a.sh": True, "tools/b.sh": True})
        with self.assertRaises(ToolError):                               # only paths that are applied can be named
            self.mounts.apply("x", sha, paths=["tools/a.sh"], executable=["tools/b.sh"])
        self.mounts.apply("x", sha, executable=["tools/b.sh"])
        self.assertEqual(os.stat(os.path.join(self.root, "tools/a.sh")).st_mode & 0o777, 0o644)
        self.assertEqual(os.stat(os.path.join(self.root, "tools/b.sh")).st_mode & 0o777, 0o755)

    def test_a_name_that_a_restored_guest_still_has(self):
        def request(op, timeout=None, **kw):
            raise AgentError({"message": "a mount of that name exists", "errno": 17})
        m = context.ContextMounts(mock.Mock(request=request), roots=[self.root], cas=os.path.join(self.t, "cas"))
        self.addCleanup(m.close)
        with self.assertRaisesRegex(ToolError, "coal_restore.*use another name"):
            m.mount(self.root, "x")

    def test_unknown_mount(self):
        with self.assertRaises(ToolError):
            self.mounts.diff("nope")
        with self.assertRaises(ToolError):
            self.mounts.apply("nope", "0" * 64)


if __name__ == "__main__":
    unittest.main()
