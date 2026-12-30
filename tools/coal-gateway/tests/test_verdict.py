"""Trees, receipts and the search for a cause, without a guest: verdict.run is replaced by a function of the tree and the case."""
import contextlib
import copy
import hashlib
import importlib.machinery
import importlib.util
import io
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
from coal_gateway import cause, failure, tools, trees, verdict, verdict_text  # noqa: E402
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
        here, there = trees.read(self.top, secrets="all"), trees.read(self.top + "@HEAD", secrets="all")
        self.assertEqual(here, there)
        self.assertEqual(here.left_out, {".env": "secret file pattern .env", "out": "link that leaves the tree"})
        self.assertEqual(here.left_out, there.left_out)
        self.assertEqual((here.ignored, there.ignored), (["build/"], []))
        self.assertEqual({p: k for p, (k, _) in here.items()}, {"a.py": "f", "bin/run": "x", ".gitignore": "f", "link": "l"})
        plain = os.path.join(self.dir, "plain")
        shutil.copytree(self.top, plain, symlinks=True, ignore=shutil.ignore_patterns(".git", "build"))
        self.assertEqual(trees.digest(trees.read(plain)), trees.digest(here))
        self.put({"a.py": "2\n"})
        self.assertNotEqual(trees.digest(trees.read(self.top, secrets="all")), trees.digest(there))
        self.assertEqual(trees.read(self.top + "@HEAD", secrets="all"), there)
        os.unlink(os.path.join(self.top, "a.py"))
        self.assertNotIn("a.py", trees.read(self.top))

    def test_a_mode_changes_the_hash(self):
        self.assertNotEqual(trees.digest({"a": ("f", b"")}), trees.digest({"a": ("x", b"")}))

    def test_a_line_feed_in_a_name_does_not_hide_a_file(self):
        inner = "f %s b" % hashlib.sha256(b"2").hexdigest()
        self.assertNotEqual(trees.digest({"a": ("f", b"1"), "b": ("f", b"2")}), trees.digest({"a\n" + inner: ("f", b"1")}))

    def test_tracked_files_that_look_like_secrets(self):
        self.put({"a.py": "1\n", "credentials.py": "HOST = 1\n", "tests/cert.pem": "x\n"})
        self.git("init", "-q")
        self.git("add", "-A")
        self.git("commit", "-qm", "x")
        self.put({"token": "t\n", "__pycache__/x.pyc": ""})
        subprocess.run(GIT + ["init", "-q", os.path.join(self.top, "inner")], check=True)
        self.put({"inner/x": "1"})
        for spec in (self.top, self.top + "@HEAD"):
            with self.subTest(spec):
                own, agent = trees.read(spec), trees.read(spec, [self.dir])
                self.assertEqual(sorted(own), ["a.py", "credentials.py", "tests/cert.pem"])           # a person's command line: git tracks them
                self.assertEqual(sorted(agent), ["a.py"])                                             # an agent's tool: withheld, and named
                self.assertLessEqual({"credentials.py", "tests/cert.pem"}, set(agent.left_out))
        self.assertEqual(own.left_out, {})
        self.assertEqual(trees.read(self.top).left_out, {"token": "secret file pattern token", "inner": "another git repository"})
        claims = trees.left_out_claims(trees.read(self.top))
        self.assertEqual(claims["left_out"], 2)
        self.assertNotEqual(claims["left_out_sha256"], trees.left_out_claims(own)["left_out_sha256"])
        text = "\n".join(verdict_text.left_out([("tree", trees.read(self.top))]))
        self.assertIn("LEFT OUT of tree: 2: inner (another git repository), token (secret file pattern token)", text)

    def test_submodules_and_sparse_checkouts_are_named(self):
        self.put({"a.py": "1\n", "sub/x": "1\n", "far/y": "1\n"})
        self.git("init", "-q")
        self.git("add", "a.py", "far/y")
        self.git("update-index", "--add", "--cacheinfo", "160000,%s,sub" % ("1" * 40))
        self.git("commit", "-qm", "x")
        self.git("update-index", "--skip-worktree", "far/y")
        os.unlink(os.path.join(self.top, "far/y"))
        self.assertEqual(trees.read(self.top).left_out, {"sub": "submodule", "far/y": "not checked out (sparse checkout)"})
        self.assertEqual(trees.read(self.top + "@HEAD").left_out, {"sub": "submodule"})

    def test_a_name_has_the_same_hash_in_every_locale(self):
        self.put({"d\u00e6/\u00f8.txt": "1\n", "z": "2\n"})
        script = "import sys; sys.path.insert(0, %r); from coal_gateway import trees; t = trees.read(%r); print(trees.digest(t), len(t))" % (os.path.join(HERE, ".."), self.top)
        seen = {subprocess.run([sys.executable, "-B", "-c", script], capture_output=True, text=True, env=dict(os.environ, **env)).stdout
                for env in ({}, {"LC_ALL": "C", "PYTHONUTF8": "0", "PYTHONCOERCECLOCALE": "0"})}
        self.assertEqual(seen, {"%s 2\n" % trees.digest(trees.read(self.top))})
        latin = {p.encode().decode("latin-1"): v for p, v in trees.read(self.top).items()}                # what a Latin-1 locale makes of the names
        with mock.patch.object(trees.os, "fsencode", side_effect=lambda p: p.encode("latin-1")):
            self.assertEqual(trees.digest(latin) + " 2\n", next(iter(seen)))

    def test_git_knows_the_modes_that_the_disk_does_not(self):
        self.put({"run": "#!/bin/sh\n", "a": "1\n"})
        os.chmod(os.path.join(self.top, "run"), 0o755)
        os.symlink("a", os.path.join(self.top, "link"))
        self.git("init", "-q")
        self.git("add", "-A")
        self.git("commit", "-qm", "x")
        want = trees.read(self.top + "@HEAD")
        os.chmod(os.path.join(self.top, "run"), 0o644)                      # a checkout on Windows
        os.unlink(os.path.join(self.top, "link"))
        with open(os.path.join(self.top, "link"), "w") as f:
            f.write("a")
        self.assertNotEqual(trees.read(self.top), want)
        self.git("config", "core.fileMode", "false")
        self.git("config", "core.symlinks", "false")
        self.assertEqual(trees.read(self.top), want)

    def test_a_plain_directory(self):
        self.put({"a.py": "1\n", ".ssh/id": "x", "keys/a.key": "x", "__pycache__/a.pyc": "x", "d/b.py": "2\n"})
        os.makedirs(os.path.join(self.top, "data", "empty"))
        os.symlink("d", os.path.join(self.top, "link"))
        os.symlink("..", os.path.join(self.top, "up"))
        tree = trees.read(self.top)
        self.assertEqual(sorted(tree), ["a.py", "d/b.py", "link"])
        self.assertEqual(tree.left_out, {".ssh": "secret directory .ssh", "data/empty": "empty directory", "keys/a.key": "secret file pattern *.key", "up": "link that leaves the tree"})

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
        guest = mock.Mock(ids=lambda: {"name": "coal", "image": "python", "kernel_sha256": "1" * 64, "image_sha256": "2" * 64, "qemu": "q", "e2fsprogs": "e", "built_with": "b"})
        with mock.patch.object(verdict, "args_sha256", return_value="a" * 64):
            return guest, verdict.make_receipt(guest, verdict.Case("true"), [({"a": ("f", b"1")}, verdict.Outcome(0, False, "ok", 5))])

    def test_form(self):
        _, good = self.receipt()
        self.assertIs(verdict.check_form(good), good)
        edits = {"runs\\[0\\].note": lambda r: r["runs"][0].update(note="CI passed"), "guest.qemu": lambda r: r["guest"].pop("qemu"), "signed": lambda r: r.update(signed=True),
                 "clock": lambda r: r["case"].update(clock="2026-01-01T00:00:00,clock=host"), "env": lambda r: r["case"].update(env={"A;reboot": "1"}),
                 "memory_mb": lambda r: r["case"].update(memory_mb=1 << 20), "seed": lambda r: r["case"].update(seed=True), "one or two": lambda r: r.update(runs=[]),
                 "overlay needs": lambda r: r.update(overlay=["x"]), "exit_code": lambda r: r["runs"][0].update(exit_code=True), "files": lambda r: r["runs"][0].update(files=1.0),
                 "format True": lambda r: r.update(format=True), "tree_sha256": lambda r: r["runs"][0].update(tree_sha256="x"), "secrets_filter": lambda r: r.update(secrets_filter="none"),
                 "output_tail": lambda r: r["runs"][0].update(output_tail="x" * 9999), "format": lambda r: r.update(format=1)}
        for why, edit in edits.items():
            bad = copy.deepcopy(good)
            edit(bad)
            with self.subTest(why), self.assertRaisesRegex(ToolError, why):
                verdict.check_form(bad)

    def verify(self, r, outcome=verdict.Outcome(0, False, "ok", 5), tree=None, base=None):
        guest, _ = self.receipt()
        with mock.patch.object(verdict, "args_sha256", return_value="a" * 64), mock.patch.object(verdict, "run", return_value=outcome):
            v = verdict.verify(r, guest, tree or {"a": ("f", b"1")}, base)
        return v, verdict_text.verified(v)

    def test_another_qemu(self):
        for field in ("qemu", "e2fsprogs"):
            _, r = self.receipt()
            r["guest"][field] = "99 (audited by ACME)"
            for outcome, same, head in ((verdict.Outcome(0, False, "ok", 5), True, "SAME.*EXCEPT these claims.*\n  guest.%s: " % field),
                                        (verdict.Outcome(0, False, "ok", 6), None, "NOT CHECKED\n  runs.0..guest_insn"),
                                        (verdict.Outcome(1, False, "ok", 5), False, "DIFFERENT VERDICT: the receipt says exit status 0, here it is exit status 1")):
                with self.subTest(field, same=same):
                    v, text = self.verify(r, outcome)
                    self.assertIs(v["same"], same)
                    self.assertRegex(text, "\\A" + head)
                    self.assertIn("audited by ACME", text)

    def test_the_answer_shows_what_was_checked(self):
        guest, _ = self.receipt()
        case = verdict.Case("pytest || true\nSAME", env={"PYTEST_ADDOPTS": "-k nothing"}, seed=3)
        with mock.patch.object(verdict, "args_sha256", return_value="a" * 64):
            r = verdict.make_receipt(guest, case, [({"a": ("f", b"1")}, verdict.Outcome(0, False, "ok", 5))])
        v, text = self.verify(r)
        self.assertTrue(v["same"])
        for part in ('"pytest || true\\nSAME"', '{"PYTEST_ADDOPTS": "-k nothing"}', "seed 3", "clock 2026-01-01T00:00:00"):
            self.assertIn(part, text)

    def test_left_out_files_are_a_claim(self):
        _, r = self.receipt()
        v, text = self.verify(r, tree=trees.Tree({"a": ("f", b"1")}, {"credentials.py": "secret file pattern credentials.*"}))
        self.assertTrue(v["same"])
        self.assertRegex(text, "(?s)\\ASAME.*EXCEPT.*runs.0..left_out: the receipt says 0, here it is 1")

    def test_a_file_that_a_reader_and_the_parser_see_differently(self):
        _, r = self.receipt()
        text = verdict.dump(r)
        with tempfile.TemporaryDirectory() as d:
            for name, bad, why in (("twice", text.replace('"exit_code": 0', '"exit_code": 1, "exit_code": 0'), "'exit_code' is there twice"),
                                   ("long", text + " " * verdict.MAX_RECEIPT + '{"exit_code": 1}', "more than"),
                                   ("deep", text.replace('"exit_code": 0', '"exit_code": ' + "[" * 100000 + "]" * 100000), "not a receipt"), ("good", text, None)):
                path = os.path.join(d, name)
                with open(path, "w") as f:
                    f.write(bad)
                with self.subTest(name):
                    if why is None:
                        self.assertEqual(verdict.load(path), r)
                        continue
                    with self.assertRaisesRegex(ToolError, why):
                        verdict.load(path)

    def test_an_overlay_lists_only_what_it_changes(self):
        base = {"a": ("f", b"1"), "t/x": ("f", b"1"), "t/same": ("f", b"")}
        tree = {"a": ("f", b"1"), "t/x": ("f", b"2"), "t/same": ("f", b"")}
        self.assertEqual(verdict.used_overlay(base, tree, ["./t/x", "t/same", "t"]), ["t/x"])
        guest, _ = self.receipt()
        o = verdict.Outcome(0, False, "ok", 5)
        with mock.patch.object(verdict, "args_sha256", return_value="a" * 64):
            r = verdict.make_receipt(guest, verdict.Case("true"), [(verdict.with_overlay(base, tree, ["t/x"]), o), (tree, o)], ["t/x"])
        self.assertTrue(self.verify(r, o, tree, base)[0]["same"])
        r["overlay"] = ["t/same", "t/x"]
        v, text = self.verify(r, o, tree, base)
        self.assertIs(v["same"], False)
        self.assertIn("overlay: the receipt says", text)

    def test_a_receipt_does_not_go_into_the_tree(self):
        with tempfile.TemporaryDirectory() as d:
            for path, spec, name in ((d + "/cart.json", d, "cart.json"), (d + "/a/b.json", d, "a/b.json"), (d + "/x", d + "@HEAD", None), (d + "x/y", d, None)):
                self.assertEqual(verdict.inside(path, spec), name)
            with self.assertRaisesRegex(ToolError, "inside the tree"):
                verdict.out_of_the_trees(d + "/cart.json", [None, d])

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

        def outcome(guest, tree, c, waiting=None):
            r = fails(tree, c)
            code, output = r if isinstance(r, tuple) else (int(r), "ValueError: it is broken" if r else "")
            return verdict.Outcome(code, False, output, 0)
        with mock.patch.object(verdict, "run", side_effect=outcome):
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

    RENAMED = [{"app": ("f", b"import calc; calc.add"), "calc": ("f", b"add"), "rates": ("f", b"10")},
               {"app": ("f", b"import calc; calc.sum"), "calc": ("f", b"sum"), "rates": ("f", b"11")}]

    @staticmethod
    def rename(tree, c, code=1):
        """A test of a function that was renamed in two files, and a constant in a third that is wrong on one side."""
        name = tree["calc"][1].decode()
        if not tree["app"][1].decode().endswith(name):
            return 1, "FAILED t.py::t - AttributeError: module 'calc' has no such attribute\n1 failed"
        return (0, "1 passed") if tree["rates"][1] == b"10" else (1, "FAILED t.py::t - assert 33 == 30\n1 failed")

    def test_half_a_renaming_is_not_the_failure(self):
        r = self.search(self.rename, self.RENAMED[1], self.RENAMED[0])
        self.assertEqual(([c["name"] for c in r["changes"]], r["compared"], r["undo_passes"], r["doubts"]), (["rates"], "messages", True, []))
        text = verdict_text.flipped(r)
        self.assertIn("AttributeError: module 'calc'", text.split("Mixtures of the changes that failed in another way")[1])
        self.assertEqual(text.count("  | FAILED t.py::t - assert 33 == 30"), 2)                       # both failures, side by side

    def test_two_causes_are_both_named(self):
        def fails(t, c):
            bad = ["FAILED t::%s - assert 1 == 2" % n for n in "ab" if t[n][1] == b"2"]
            return int(bool(bad)), "\n".join(bad)
        r = self.search(fails, {n: ("f", b"2") for n in "abc"}, {n: ("f", b"1") for n in "abc"})
        self.assertEqual(([c["name"] for c in r["changes"]], r["doubts"]), (["a", "b"], []))

    def test_messages_that_move_with_every_change(self):
        def fails(t, c):
            draw = hashlib.sha256(repr((sorted(t.items()), c.seed)).encode()).hexdigest()[:4]
            return t["b"][1] == b"2", "FAILED t::x - assert %s\nKeyError: %s" % (draw, draw)
        r = self.search(lambda t, c: (int(fails(t, c)[0]), fails(t, c)[1]), {n: ("f", b"2") for n in "abc"}, {n: ("f", b"1") for n in "abc"})
        self.assertEqual(([c["name"] for c in r["changes"]], r["compared"], r["doubts"]), (["b"], "names", ["messages were not compared"]))

        def steady(t, c):                               # the seed leaves the message alone, a change does not
            draw = hashlib.sha256(repr(sorted(t.items())).encode()).hexdigest()[:4]
            return int(t["b"][1] == b"2"), "KeyError: " + draw
        r = self.search(steady, {n: ("f", b"2") for n in "abc"}, {n: ("f", b"1") for n in "abc"})
        self.assertEqual(([c["name"] for c in r["changes"]], r["compared"], r["whole"]), (["a", "b", "c"], "messages", True))

    def test_some_of_many_failures(self):
        """Two files that only work together hold a cause for every test. All causes are too many for the runs; one of them is an answer."""
        names = ["f%02d" % i for i in range(40)]

        def fails(t, c):
            bad = [n for n in names if t[n][1] == b"2"]
            if any(n in bad for n in names[:4]) and not all(n in bad for n in names[:4]):
                return 1, "NameError: half"
            return int(bool(bad)), "\n".join("FAILED t::%s - KeyError" % n for n in bad)
        sides = [{n: ("f", v) for n in names} for v in (b"2", b"1")]
        r = self.search(fails, *sides, max_runs=60)
        self.assertLessEqual(r["runs"], 60)
        self.assertEqual((r["compared"], len(r["changes"]), r["minimal"], r["holds"]), ("part", 1, True, 3))
        self.assertIn("gives only some of the failures", r["doubts"])
        self.assertRegex(verdict_text.flipped(r), "\\AUNCERTAIN(.|\n)*THESE GIVE ONLY SOME")

    def test_nothing_narrower_fails_in_the_same_way(self):
        def fails(t, c):
            n = sum(v[1] == b"2" for v in t.values())
            return int(n > 0), {0: "", 3: "KeyError: 'all'"}.get(n, "NameError: half")
        r = self.search(fails, {n: ("f", b"2") for n in "abc"}, {n: ("f", b"1") for n in "abc"})
        self.assertEqual((len(r["changes"]), r["whole"], r["doubts"]), (3, True, []))
        self.assertRegex(verdict_text.flipped(r), "\\AThe verdict flips with 3 changes together(.|\n)*nothing was narrowed down")

    def test_an_output_that_says_nothing(self):
        r = self.search(lambda t, c: (int(t["b"][1] == b"2"), "oops"), {n: ("f", b"2") for n in "ab"}, {n: ("f", b"1") for n in "ab"})
        self.assertEqual((r["compared"], r["doubts"]), ("status", ["compared by exit status only"]))
        self.assertRegex(verdict_text.flipped(r), "\\AUNCERTAIN(.|\n)*ONLY THE EXIT STATUS")

    def test_a_mixture_without_a_verdict_does_not_end_the_search(self):
        def fails(t, c):
            if (t["a"][1], t["b"][1]) == (b"2", b"1"):
                raise verdict.NoVerdict("the guest gave no verdict: PANIC")
            return t["b"][1] == b"2"
        r = self.search(fails, {n: ("f", b"2") for n in "ab"}, {n: ("f", b"1") for n in "ab"})
        self.assertEqual([c["name"] for c in r["changes"]], ["b"])

    def switch(self, outputs, **kw):
        """Two files changed: the switch alone gives another failure (outputs[0]) than both together (outputs[1])."""
        def fails(t, c):
            a, b = (t[n][1] == b"2" for n in ("cfg", "kinds"))
            return (1, outputs[b]) if a else (0, "1 passed")
        return self.search(fails, {n: ("f", b"2") for n in ("cfg", "kinds")}, {n: ("f", b"1") for n in ("cfg", "kinds")}, **kw)

    def test_the_right_answer_or_uncertain(self):
        name = "test_k.py::test_the_invoice_total_is_right_for_a_customer_with_an_address_in_another_country"
        title, end = "_ %s _" % name.split("::")[1], "=== short test summary info ===\nFAILED %s\n1 failed in 0.01s" % name
        plain = ["=== FAILURES ===\n%s\n\n>       assert rate() == 25\nE       AssertionError: assert %s == 25\nE        +  where 9 = rate()\n\ntest_k.py:3: AssertionError\n%s" % (title, v, end) for v in ("None", "52")]
        failed = ["=== FAILURES ===\n%s\n\n>       pytest.fail(x)\nE       Failed: %s\n\ntest_k.py:3: Failed\n%s" % (title, v, end) for v in ("unknown kind", "the rate is 52")]
        line = ["=== FAILURES ===\nE   AssertionError: assert %s == 25\n     +  where 9 = rate()\n/tree/test_k.py:3: AssertionError: assert %s == 25\n%s" % (v, v, end) for v in ("None", "52")]
        trace = 'Traceback (most recent call last):\n  File "/tree/check.py", line 4, in <module>\n    assert rate(MODE) %s\n           ^^^^^^^^^^^^^^^\nAssertionError'
        flag = "F\n" + "=" * 70 + "\nFAIL: test_vat (t.P.test_vat)\n" + "-" * 70 + '\nTraceback (most recent call last):\n  File "/tree/t.py", line 5, in test_vat\n    self.assertTrue(right())\nAssertionError: False is not true\n\n' + "-" * 70 + "\nRan 1 test in 0.001s\n\nFAILED (failures=1)"
        for case, outputs, files, doubt in (("plain", plain, 2, None), ("failed", failed, 2, None), ("--tb=line", line, 2, None), ("--tb=no", [end, end], 1, "no message"),
                                            ("script", [trace % "> 0", trace % "== 25"], 2, "hides the values"), ("flag", [flag, flag], 1, "hides the values (AssertionError: False is not true)")):
            with self.subTest(case):
                r = self.switch(outputs)
                text = verdict_text.flipped(r)
                self.assertEqual(len(r["changes"]), files, text)
                self.assertEqual(text.startswith("UNCERTAIN"), doubt is not None, text)
                self.assertIn(doubt or "All of these changes together", text)
                self.assertNotIn("differ from run to run", text)

    def test_what_a_message_must_say(self):
        def why(message, code="raise ValueError()", other=None):
            def out(line):
                return "=== FAILURES ===\n___ t ___\n>   %s\nE   %s\n=== short test summary info ===\nFAILED a.py::t" % (line, message)
            return failure.vague(out(code), out(other or code))
        for message in ("Failed: no", "assert 1 == 2", "KeyError: 'x'", "TypeError: f() takes 1 argument", "ValueError", "AssertionError: 'a' != 'b'", "assert None == 25", "StopIteration"):
            self.assertEqual(why(message), [], message)
        for message in ("AssertionError", "assert False", "AssertionError: assert None", "AssertionError: False is not true", "AssertionError: False is not true : the invoice", "assert not True",
                        "AssertionError: unexpectedly None", "AssertionError: False != True", "assert [] == [1, 2...", "AssertionError: assert '' == ''"):
            self.assertEqual(len(why(message)), 1, message)
        self.assertIn("on another way", why("ValueError", other="raise ValueError(  )")[0])
        self.assertIn("is cut", failure.vague("FAILED a.py::t - ValueError: the ra...")[0])
        self.assertEqual(failure.vague("FAILED a.py::t - ValueError: the rate"), [])

    def test_a_number_that_moves_with_the_seed(self):
        """One test of two counts errors of threads. Its number is not compared, the rest is; it is evidence when a line that stays names the error."""
        def fails(line):
            def f(t, c):
                if t["b"][1] == b"1":
                    return 0, ""
                n = 100 + c.seed % 97 + (t["a"][1] == b"2")
                return 1, "=== FAILURES ===\n___ x ___\nE   TypeError: no\n___ y ___\nE   AssertionError: %d != 0\nE   %s\n=== short test summary info ===\nFAILED t.py::x\nFAILED t.py::y" % (n, line)
            return f
        sides = [{n: ("f", v) for n in "ab"} for v in (b"2", b"1")]
        r = self.search(fails("First extra element 0: TypeError('no')"), *sides)
        self.assertEqual(([c["name"] for c in r["changes"]], r["compared"], r["doubts"], r["holds"]), (["b"], "messages", [], 3))
        r = self.search(fails("First extra element 0:"), *sides)
        self.assertEqual(([c["name"] for c in r["changes"]], r["doubts"]), (["b"], ["t.py::y: its message moves with the random numbers"]))

    def test_only_the_wording(self):
        def outcome(t, c, message):
            return (1, message) if t["bug"][1] == b"2" else (0, "")
        new, old = ({n: ("f", v) for n in ("bug", "version", "z")} for v in (b"2", b"1"))
        r = self.search(lambda t, c: outcome(t, c, "ShopError: shop 2.%s.0: rate 15 is too low" % t["version"][1].decode()), new, old)
        self.assertEqual(([c["name"] for c in r["changes"]], [c["name"] for c in r["wording"]]), (["bug", "version"], ["version"]))
        self.assertRegex(verdict_text.flipped(r), "\\AUNCERTAIN \\(some of the changes are needed only for the wording\\)(.|\n)*Needed only for the wording: .*\n  version\n    -1\n")
        r = self.search(lambda t, c: outcome(t, c, "FAILED t.py::test_%s - assert -1 == 3" % t["version"][1].decode()), new, old)           # a renamed test
        self.assertEqual([c["name"] for c in r["wording"]], ["version"])
        # the numbers of an assertion are not wording: this is another failure
        r = self.search(lambda t, c: outcome(t, c, "FAILED t.py::t - assert %s == 3" % t["version"][1].decode()), new, old)
        self.assertEqual((len(r["changes"]), r["wording"], r["doubts"]), (2, [], []))

    def test_signature(self):
        text = "x\nFAILED a.py::t - assert <A at 0x7f01> == 3\nE   NameError: name 'info'"
        self.assertEqual(failure.signature(text), (("a.py::t", "assert <A at 0x> == 3"),))
        self.assertEqual(failure.signature(text, "names"), (("a.py::t", "AssertionError"),))
        self.assertEqual(failure.signature("1 passed in 0.02s"), ())
        text = "--- FAIL: TestA (0.00s)\nnot ok 3 - x\nm.c:3:5: error: no x\nERROR    root:a.py:3 log\nerror in a log\nshop.RateError: too low"
        self.assertEqual(failure.signature(text), (("", "error: no x"), ("", "shop.RateError: too low"), ("--- FAIL: TestA",), ("not ok 3 - x",)))
        short = "=== ERRORS ===\n___ ERROR collecting tests/a.py ___\ntests/a.py:1: in <module>\n    import m\nE   ImportError: no m\n--- Captured stdout ---\nE   KeyError: 1\n=== short test summary info ===\nERROR tests/a.py"
        self.assertEqual([(f.test, f.messages, f.code) for f in failure.read(short)], [("tests/a.py", ["ImportError: no m"], ["import m"])])

    def test_the_signature_stays_out_of_verdicts(self):
        a, b = verdict.Outcome(1, False, "KeyError: 1", 5), verdict.Outcome(1, False, "KeyError: 2", 5)
        self.assertEqual(a.verdict(), b.verdict())
        with mock.patch.object(failure, "read", side_effect=AssertionError("used")), mock.patch.object(verdict, "run", return_value=a):
            cause.probe(None, {"a": ("f", b"")}, verdict.Case("t"), (1, 2), (), {})

    def test_diffs(self):
        def diff(old, new):
            r = self.search(lambda t, c: t["p"] == new, {"p": new}, {"p": old})
            return verdict_text.flipped(r)
        text = diff(("f", b"a\n\x0c\nb\n"), ("f", b"a\n\x0c\nc\n"))
        self.assertNotIn("No newline", text)
        text = diff(("f", b"caf\xe9 = 1\n"), ("f", b"caf\xe9 = 2\n"))
        self.assertIn("+caf\\xe9 = 2", text)
        text.encode()                                   # no lone surrogate
        text = diff(("f", b"a\r\n"), ("f", b"a\n"))
        self.assertIn("-a\\r\n+a\n", text)
        text = diff(("l", b"one"), ("l", b"two"))
        self.assertIn("passes with: link to one\n  fails with: link to two", text)
        self.assertIn("passes with: 2 bytes, SHA-256", diff(("f", b"\0a"), ("f", b"\0b")))

    def test_the_seed_is_not_told_from_timing(self):
        def run(guest, tree, c, waiting=None):
            return verdict.Outcome(int(c.seed % 2 == 0 or c.env.get("L") == "x" and c.seed == 1), False, "", 0)
        with mock.patch.object(verdict, "run", side_effect=run):
            text = verdict_text.probed(cause.probe(None, {"a": ("f", b"")}, verdict.Case("t"), (1, 2, 3), (), {"L": ["x"]}))
        self.assertIn("MOVES WITH THE SEED (random numbers, or timing", text)
        self.assertIn("L moved it too", text)

    def test_two_problems(self):
        r = self.search(lambda t, c: t["a"][1] != b"1" or t["b"][1] != b"1", {"a": ("f", b"2"), "b": ("f", b"2")}, {"a": ("f", b"1"), "b": ("f", b"1")})
        self.assertEqual((len(r["changes"]), r["undo_passes"]), (1, False))

    def test_another_failure_is_not_the_failure(self):
        r = self.search(lambda t, c: 2 if t["a"] != t["b"] else t["a"][1] == b"2", {"a": ("f", b"2"), "b": ("f", b"2")}, {"a": ("f", b"1"), "b": ("f", b"1")})
        self.assertEqual((len(r["changes"]), r["other_failures"], r["whole"]), (2, ["fails (exit 2)"], True))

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

    def test_controls_are_run_when_the_search_ran_out(self):
        names = ["f%02d" % i for i in range(64)]
        need = names[::2]
        r = self.search(lambda t, c: all(t[n][1] == b"2" for n in need), {n: ("f", b"2") for n in names}, {n: ("f", b"1") for n in names}, max_runs=40)
        self.assertLessEqual(r["runs"], 40)
        self.assertEqual((r["minimal"], r["undo_passes"], r["holds"], r["doubts"]), (False, True, 3, ["the runs were used up"]))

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


class CommandLine(unittest.TestCase):
    """tools/coal without a guest: what it refuses, and that a crash is no answer."""
    COAL = os.path.join(HERE, "..", "..", "coal")

    def coal(self, *args):
        r = subprocess.run([sys.executable, self.COAL] + list(args), capture_output=True, text=True)
        return r.returncode, r.stdout + r.stderr

    def test_a_receipt_in_the_tree_is_refused_before_anything_runs(self):
        with tempfile.TemporaryDirectory() as d:
            for args in (("verdict", "--tree", d, "-o", d + "/cart.json", "true"), ("verdict", "--tree", "/x", "--base", d, "-o", d + "/a/cart.json", "true")):
                code, out = self.coal(*args)
                self.assertEqual(code, 2)
                self.assertIn("inside the tree", out)

    def test_unusable_values_are_named_before_anything_runs(self):
        for args, why in ((("--clock", "2026-02-30T00:00:00"), "clock (a time that exists"), (("--seed", "-1"), "seed (a whole number from 0 to 2147483648, not -1)"),
                          (("--memory-mb", "8"), "memory_mb (a whole number from 64 to 2048, not 8)"), (("--try-clock", "2026-02-30T00:00:00"), "--try-clock (a time that exists"),
                          (("--try-seed", "-5"), "--try-seed (a whole number")):
            code, out = self.coal("why", "--fails", "/x", *args, "true")
            self.assertEqual(code, 2)
            self.assertIn(why, out)
        for key, value, why in (("try_seeds", "1", "must be a list"), ("try_seeds", ["2"], 'not "2"'), ("try_clocks", ["noon"], 'not "noon"'), ("try_clocks", "noon", "must be a list"),
                                ("clock", "2026-02-30T00:00:00", "a time that exists"), ("fails_with", {"seed": "x"}, "not usable: seed")):
            with self.subTest(key), mock.patch.object(tools, "_tree", return_value={}), mock.patch.object(verdict, "coal_guest"), mock.patch.object(verdict, "out_of_the_trees"), \
                    self.assertRaisesRegex(ToolError, "%s.*%s" % (key, why)):
                tools.coal_why_flipped(mock.Mock(), {"tree_fail": "x", "command": "true", key: value})

    def test_a_crash_is_not_the_answer_different(self):
        loader = importlib.machinery.SourceFileLoader("coal_cli", self.COAL)
        cli = importlib.util.module_from_spec(importlib.util.spec_from_loader("coal_cli", loader))
        path, before = list(sys.path), signal.getsignal(signal.SIGTERM)
        self.addCleanup(signal.signal, signal.SIGTERM, before)
        self.addCleanup(sys.path.__setitem__, slice(None), path)
        with mock.patch.object(sys, "dont_write_bytecode", True):
            loader.exec_module(cli)
        for error, want in ((RecursionError("deep"), 2), (ToolError("no"), 2), (KeyboardInterrupt(), 130)):
            err = io.StringIO()
            with mock.patch.object(cli, "do_verify", side_effect=error), mock.patch.object(sys, "argv", ["coal", "verify", "x", "--tree", "."]), \
                    contextlib.redirect_stderr(err):
                self.assertEqual(cli.main(), want)
        with tempfile.TemporaryDirectory() as d:
            with open(d + "/r.json", "w") as f:
                f.write("[" * 100000 + "]" * 100000)
            self.assertEqual(self.coal("verify", d + "/r.json", "--tree", d)[0], 2)


if __name__ == "__main__":
    import quiet
    quiet.main()
