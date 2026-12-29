"""Trees, receipts and the search for a cause, without a guest: verdict.run is replaced by a function of the tree and the case."""
import copy
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
from coal_gateway import cause, tools, trees, verdict  # noqa: E402
from coal_gateway.errors import ToolError  # noqa: E402

GIT = ["git", "-c", "user.name=t", "-c", "user.email=t@example.org", "-c", "init.defaultBranch=main"]


class Trees(unittest.TestCase):
    def setUp(self):
        self.dir = os.path.realpath(tempfile.mkdtemp(prefix="coal-tree-"))
        self.addCleanup(shutil.rmtree, self.dir, True)
        self.top = os.path.join(self.dir, "repo")

    def put(self, files, top=None):
        for path, text in files.items():
            full = os.path.join(top or self.top, path)
            os.makedirs(os.path.dirname(full), exist_ok=True)
            with open(full, "w") as f:
                f.write(text)

    def git(self, *args):
        subprocess.run(GIT + ["-C", self.top] + list(args), check=True, capture_output=True)

    def test_a_directory_and_its_commit_are_the_same_tree(self):
        self.put({"a.py": "1\n", "bin/run": "#!/bin/sh\n", ".gitignore": "build/\n", ".env": "KEY=1\n"})
        os.chmod(os.path.join(self.top, "bin/run"), 0o755)
        os.symlink("a.py", os.path.join(self.top, "link"))
        os.symlink("/etc/passwd", os.path.join(self.top, "out"))
        self.git("init", "-q")
        self.git("add", "-A", "-f")
        self.git("commit", "-qm", "x")
        self.put({"build/junk": "x", "__pycache__/a.pyc": "x"})
        here, there = trees.read(self.top), trees.read(self.top + "@HEAD")
        self.assertEqual(here, there)
        self.assertEqual({p: k for p, (k, _) in here.items()}, {"a.py": "f", "bin/run": "x", ".gitignore": "f", "link": "l"})
        plain = os.path.join(self.dir, "plain")
        shutil.copytree(self.top, plain, symlinks=True, ignore=shutil.ignore_patterns(".git", "build"))
        self.assertEqual(trees.digest(trees.read(plain)), trees.digest(here))
        self.put({"a.py": "2\n"})
        self.assertNotEqual(trees.digest(trees.read(self.top)), trees.digest(there))
        self.assertEqual(trees.read(self.top + "@HEAD"), there)
        os.unlink(os.path.join(self.top, "a.py"))
        self.assertNotIn("a.py", trees.read(self.top))

    def test_a_mode_changes_the_hash(self):
        self.assertNotEqual(trees.digest({"a": ("f", b"")}), trees.digest({"a": ("x", b"")}))

    def test_refused(self):
        self.put({"a.py": "1\n"})
        self.git("init", "-q")
        other = os.path.join(self.dir, "other")
        os.mkdir(other)
        for spec, roots, why in ((self.top, [], "COAL_CONTEXT_ROOTS"), (self.top, [other], "not inside"), (other, [other], "no files"), (self.top + "@nope", None, "revision"),
                                 (self.top + "@--output=x", None, "revision"), (other + "@HEAD", None, "not a git repository"), (self.dir + "/missing", None, "not a directory")):
            with self.subTest(spec), self.assertRaisesRegex(ToolError, why):
                trees.read(spec, roots)

    def test_a_repository_outside_the_roots_is_not_read(self):
        self.put({"a.py": "1\n"})
        self.git("init", "-q")
        self.git("add", "a.py")
        self.git("commit", "-qm", "x")
        inside = os.path.join(self.dir, "inside", "w")
        self.put({".git": "gitdir: %s/.git\n" % self.top}, inside)
        with self.assertRaisesRegex(ToolError, "outside the allowed roots"):
            trees.read(inside + "@HEAD", [os.path.dirname(inside)])


class Receipts(unittest.TestCase):
    def receipt(self):
        guest = mock.Mock(ids=lambda: {"name": "coal", "image": "python", "kernel_sha256": "k", "image_sha256": "i", "qemu": "q", "e2fsprogs": "e", "built_with": "b"})
        with mock.patch.object(verdict, "args_sha256", return_value="a"):
            return guest, verdict.make_receipt(guest, verdict.Case("true"), [({"a": ("f", b"1")}, verdict.Outcome(0, False, "ok", 5))])

    def test_form(self):
        _, good = self.receipt()
        self.assertIs(verdict.check_form(good), good)
        edits = {"runs\\[0\\].note": lambda r: r["runs"][0].update(note="CI passed"), "guest.qemu": lambda r: r["guest"].pop("qemu"), "signed": lambda r: r.update(signed=True),
                 "clock": lambda r: r["case"].update(clock="2026-01-01T00:00:00,clock=host"), "env": lambda r: r["case"].update(env={"A;reboot": "1"}),
                 "memory_mb": lambda r: r["case"].update(memory_mb=1 << 20), "seed": lambda r: r["case"].update(seed=True), "one or two": lambda r: r.update(runs=[]),
                 "overlay needs": lambda r: r.update(overlay=["x"]), "format": lambda r: r.update(format=1)}
        for why, edit in edits.items():
            bad = copy.deepcopy(good)
            edit(bad)
            with self.subTest(why), self.assertRaisesRegex(ToolError, why):
                verdict.check_form(bad)

    def test_another_qemu(self):
        guest, r = self.receipt()
        tree = {"a": ("f", b"1")}
        r["guest"]["qemu"] = "older"
        for insn, same in ((5, True), (6, None)):
            with mock.patch.object(verdict, "args_sha256", return_value="a"), mock.patch.object(verdict, "run", return_value=verdict.Outcome(0, False, "ok", insn)):
                v = verdict.verify(r, guest, tree)
            self.assertIs(v["same"], same)
            self.assertIn("guest.qemu", v["notes"][0])

    def test_other_build_tools_are_named(self):
        guest, r = self.receipt()
        r["guest"].update(kernel_sha256="other", built_with="cc 99")
        v = verdict.verify(r, guest, {"a": ("f", b"1")})
        self.assertIsNone(v["same"])
        self.assertIn("cc 99", v["notes"][1])

    def test_a_bare_kernel_has_no_paths_and_the_same_segments(self):
        def elf(debug):
            head = b"\x7fELF\2\1\1" + bytes(9) + struct.pack("<HHIQQQIHHHHHH", 2, 62, 1, 0x1000, 64, 0x3000 + len(debug), 0, 64, 56, 1, 64, 9, 8)
            return (head + struct.pack("<IIQQQQQQ", 1, 5, 0x1000, 0x1000, 0x1000, 4, 4, 0x1000)).ljust(0x1000, b"\0") + b"code" + b"\0" * 0x1ffc + debug
        a, b = verdict.bare_elf(elf(b"/home/a/kernel.c")), verdict.bare_elf(elf(b"/somewhere/else/kernel.c"))
        self.assertEqual(a, b)
        self.assertEqual((a[0x1000:], a[64:120]), (b"code", elf(b"")[64:120]))
        self.assertEqual((struct.unpack_from("<Q", a, 40), struct.unpack_from("<3H", a, 58)), ((0,), (64, 0, 0)))
        with self.assertRaisesRegex(ToolError, "ELF"):
            verdict.bare_elf(b"\0" * 200)

    def test_overlay(self):
        old, new = {"a": 1, "t/x": 1}, {"a": 2, "t/y": 2}
        self.assertEqual(verdict.with_overlay(old, new, ["t"]), {"a": 1, "t/y": 2})
        with self.assertRaisesRegex(ToolError, "no nothing"):
            verdict.with_overlay(old, new, ["nothing"])

    def test_values_stay_data(self):
        text = verdict.Case("x", env={"A": "'; reboot; '"}).script()
        out = subprocess.run(["sh", "-c", "cd() { :; }; x() { printf %s \"$A\"; }\n" + text], capture_output=True, text=True).stdout
        self.assertEqual(out, verdict.BEGIN + "\n'; reboot; '")


class Causes(unittest.TestCase):
    """fails(tree, case) stands for the guest."""

    def search(self, fails, bad, good, bad_case=None, **kw):
        case = verdict.Case("t")
        with mock.patch.object(verdict, "run", side_effect=lambda g, t, c: verdict.Outcome(int(fails(t, c)), False, "", 0)):
            return cause.why_flipped(None, cause.Side(bad, bad_case or case), cause.Side(good, case), **kw)

    def test_minimal(self):
        for want in ([3], [0, 11], [2, 3, 9], list(range(12))):
            tried = []

            def fails(xs, want=want, tried=tried):
                tried.append(xs)
                return set(want) <= set(xs)
            self.assertEqual(cause.minimal(list(range(12)), fails), want)
            self.assertNotIn([], tried)

    def test_blocks_rebuild_both_sides(self):
        old, new = ("f", b"a\nb\nc\nd\ne\nf"), ("x", b"a\nB\nc\nd\ne2\nf\ng\n")
        c = cause.Changes(cause.Side({"p": old}, verdict.Case("t")), cause.Side({"p": new}, verdict.Case("t")))
        parts = c.split(("file", "p"))
        self.assertGreater(len(parts), 2)
        self.assertEqual(c.apply(parts).tree, {"p": new})
        self.assertEqual(c.apply([]).tree, {"p": old})
        self.assertEqual(c.apply(parts, backwards=True).tree, {"p": old})
        self.assertEqual(c.apply(parts[:1]).tree["p"], ("f", b"a\nB\nc\nd\ne\nf"))

    def test_added_deleted_and_binary_files(self):
        good = {"gone": ("f", b"x"), "bin": ("f", b"\0a"), "same": ("f", b"")}
        bad = {"new": ("f", b"n\n"), "bin": ("f", b"\0b"), "same": ("f", b"")}
        r = self.search(lambda t, c: "gone" not in t and t["bin"][1] == b"\0b", bad, good)
        self.assertEqual([(c["name"], c["change"]) for c in r["changes"]], [("bin", "changed"), ("gone", "deleted")])

    def test_two_problems(self):
        r = self.search(lambda t, c: t["a"][1] != b"1" or t["b"][1] != b"1", {"a": ("f", b"2"), "b": ("f", b"2")}, {"a": ("f", b"1"), "b": ("f", b"1")})
        self.assertEqual((len(r["changes"]), r["undo_passes"]), (1, False))

    def test_another_failure_is_not_the_failure(self):
        r = self.search(lambda t, c: 2 if t["a"] != t["b"] else t["a"][1] == b"2", {"a": ("f", b"2"), "b": ("f", b"2")}, {"a": ("f", b"1"), "b": ("f", b"1")})
        self.assertEqual((len(r["changes"]), r["other_failures"]), (2, ["fails (exit 2)"]))

    def test_chance_is_said(self):
        r = self.search(lambda t, c: t["a"][1] == b"2" and c.seed == 1, {"a": ("f", b"2")}, {"a": ("f", b"1")})
        self.assertEqual((r["holds"], r["of_seeds"]), (0, len(cause.OTHER_SEEDS)))

    def test_nothing_flips(self):
        for code in (0, 1):
            with self.assertRaisesRegex(ToolError, "nothing flips"):
                self.search(lambda t, c, code=code: code, {"a": ("f", b"2")}, {"a": ("f", b"1")})

    def test_out_of_runs_keeps_the_best_answer(self):
        names = ["f%02d" % i for i in range(32)]
        r = self.search(lambda t, c: t["f09"][1] == b"2", {n: ("f", b"2") for n in names}, {n: ("f", b"1") for n in names}, max_runs=4)
        self.assertEqual((r["runs"], r["minimal"]), (4, False))
        self.assertLess(len(r["changes"]), 32)
        self.assertIn("f09", [c["name"] for c in r["changes"]])

    def test_the_tools_read_their_variables(self):
        case = tools._case({"command": "true", "env": {"A": "1"}, "seed": 2})
        self.assertEqual((case.env, case.seed), ({"A": "1"}, 2))
        self.assertEqual(tools._changed(case, {"fails_with": {"env": {"B": "2"}, "seed": 3}}, "fails_with").env, {"A": "1", "B": "2"})
        self.assertEqual(tools._case({"command": "true"}).env, {})
        for env in (["A"], {"A": 1}, {"A B": "1"}):
            with self.assertRaisesRegex(ToolError, "env"):
                tools._case({"command": "true", "env": env})

    def test_tools_are_listed(self):
        for name in ("coal_verdict", "coal_verify", "coal_why_flipped"):
            self.assertEqual(tools.BY_NAME[name].task, "always")


if __name__ == "__main__":
    import quiet
    quiet.main()
