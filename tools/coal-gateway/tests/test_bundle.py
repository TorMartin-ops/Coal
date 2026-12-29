"""Replay bundles as input from somebody else: what a bundle may name, and which edits of it a replay reports. No QEMU."""
import base64
import copy
import json
import os
import shutil
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
from coal_gateway import claims, context, recorder, tools  # noqa: E402
from coal_gateway.errors import AgentError, ToolError  # noqa: E402
from coal_gateway.frames import encode  # noqa: E402
from testkit import qemu  # noqa: E402  (recorder puts the test kit on the path)

sha = recorder._sha


class Dirs(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="coal-bundle-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        for n in ("kernel.bin", "disk.pristine.img"):
            self.put(n, b"")
        self.bundle = os.path.join(self.dir, "b")
        os.makedirs(os.path.join(self.bundle, "inputs"))

    def put(self, name, data):
        with open(os.path.join(self.dir, name), "wb") as f:
            f.write(data)


class GuestPaths(Dirs):
    """Guest paths and input files of a bundle reach debugfs and open(): both are refused before anything runs."""

    def refused(self, call, why):
        ran = mock.Mock(side_effect=AssertionError("a guest was started"))
        with mock.patch.object(recorder, "_qemu", return_value=mock.Mock(run_guest=ran, DEFAULT_SHIFT=6)), self.assertRaisesRegex(ToolError, why):
            call()

    def replay(self, **inp):
        empty = recorder.sha256_file(os.path.join(self.dir, "kernel.bin"))
        m = {"format": 1, "kind": "run", "command": "true", "seed": 1, "memory_mb": 128, "budget_s": 120, "shift": 6, "key": "0" * 32,
             "result": {"exit_code": 0, "guest_ns": 64, "serial_sha256": ""}, "kernel_sha256": empty, "disk_sha256": empty,
             "inputs": [dict({"path": "/cmd.sh", "file": "inputs/00.bin"}, **inp)]}
        with open(os.path.join(self.bundle, "manifest.json"), "w") as f:
            json.dump(m, f)
        self.put("b/inputs/00.bin", b"true")
        return lambda: recorder.replay(self.dir, self.bundle)

    def test_record_run(self):
        for path in ("/x\ndump /etc/passwd /tmp/y", "x", "/a/../b", "//cmd.sh", "", "/sbin/init"):
            self.refused(lambda p=path: recorder.record_run(self.dir, "true", {p: b""}, dest=self.dir), "refused guest path")
        self.refused(lambda: recorder.record_run(self.dir, "true", {"/cmd.sh": b"false"}, dest=self.dir), "is the command itself")

    def test_replay_of_a_bundle(self):
        self.refused(self.replay(path="/x\ndump /etc/passwd /tmp/y"), "refused guest path")
        self.refused(self.replay(path=7), "refused guest path")
        self.refused(self.replay(path="/sbin/init"), "reports the exit status")

    def test_an_input_is_a_file_of_the_bundle(self):
        os.symlink("/etc/passwd", os.path.join(self.bundle, "inputs", "link"))
        for name in ("/etc/passwd", "../manifest.json", "inputs/../manifest.json", "inputs/link", "inputs/none", "inputs/"):
            self.refused(self.replay(file=name), "inputs directory")

    def test_a_link_that_appears_after_the_check_is_not_followed(self):
        call = self.replay()
        os.unlink(os.path.join(self.bundle, "inputs", "00.bin"))
        os.symlink("/etc/passwd", os.path.join(self.bundle, "inputs", "00.bin"))
        with mock.patch.object(recorder.os.path, "islink", return_value=False):
            self.refused(call, "the input 'inputs/00.bin' of the bundle: Too many levels of symbolic links")

    def test_a_bundle_from_before_the_key_is_refused_with_the_reason(self):
        self.refused(self.replay_without_key, "no key for its result line .*record the command again")

    def replay_without_key(self):
        self.replay()
        with open(os.path.join(self.bundle, "manifest.json")) as f:
            m = json.load(f)
        del m["key"]
        with open(os.path.join(self.bundle, "manifest.json"), "w") as f:
            json.dump(m, f)
        recorder.replay(self.dir, self.bundle)

    def test_a_manifest_with_a_field_missing_is_refused(self):
        self.replay()
        with open(os.path.join(self.bundle, "manifest.json")) as f:
            m = json.load(f)
        del m["seed"], m["result"]["exit_code"]
        with open(os.path.join(self.bundle, "manifest.json"), "w") as f:
            json.dump(m, f)
        self.refused(lambda: recorder.replay(self.dir, self.bundle), "has no seed, result.exit_code")


class RunClaims(unittest.TestCase):
    """A single command: what the manifest says beside the recording is compared with the recording's own inputs."""

    LOG = "[    0.006] [INFO ] boot: options: root=ram coal.seed=1 coal.budget=120 coal.test=/bin/sh,/cmd.sh\n@@COALTEST exit=1 signal=0 timeout=0 ns=1 key=ab\n"

    def differences(self, **edit):
        files = {"/cmd.sh": b"exit 1", "/d.txt": b"q"}
        m = {"format": 1, "kind": "run", "command": "exit 1", "seed": 1, "memory_mb": 128, "budget_s": 120, "kernel_sha256": "k", "disk_sha256": "d",
             "shift": 6, "key": "ab", "files": ["/d.txt"], "root_sha256": "r", "result": {"exit_code": 1, "guest_ns": 1, "guest_insn": 0, "serial_sha256": "s", "output": ""},
             "inputs": [{"path": p, "file": "inputs/x", "sha256": sha(b)} for p, b in files.items()]}
        m.update(edit)
        return claims.check_run_inputs(m, files, "/cmd.sh") + claims.check_boot(m, self.LOG, "")

    def test_every_claim_is_held_against_the_recording(self):
        self.assertEqual(self.differences(), [])
        self.assertEqual(claims.not_checked({"result": {"qemu_icount_at_poweroff": 7}}), ["result.qemu_icount_at_poweroff"])
        for field, value in (("command", "pytest"), ("files", []), ("seed", 2), ("budget_s", 5), ("key", "cd"), ("cwd", "/work"), ("env", {"CI": "1"})):
            got = self.differences(**{field: value})
            self.assertEqual([g.split(":")[0] for g in got], [field], got)


class RunReplay(Dirs):
    """recorder.replay of a single command with a guest played by the test: its console and what init reported."""

    KEY = "ab" * 16
    BOOT = "[    0.006] [INFO ] boot: options: root=ram coal.seed=1 coal.budget=120 coal.test=/bin/sh,/cmd.sh\n[    0.010] boot: starting /sbin/init\n"

    def replay(self, console, told, exit_code=None, **edit):
        """`told`: the exit status init reported by its own channel, or None. The manifest says `exit_code` (default: what was told)."""
        line = qemu.find_result(console, self.KEY)
        status = told if told is not None else int(line.group(1))
        r = qemu.GuestResult("PASS" if status == 0 else "FAIL", "", status, self.BOOT + console, 640, from_init=told is not None)
        empty = recorder.sha256_file(os.path.join(self.dir, "kernel.bin"))
        self.put("b/inputs/00.bin", b"pytest")
        m = {"format": 1, "kind": "run", "command": "pytest", "seed": 1, "memory_mb": 128, "budget_s": 120, "shift": 6, "key": self.KEY, "files": [],
             "kernel_sha256": empty, "disk_sha256": empty, "inputs": [{"path": "/cmd.sh", "file": "inputs/00.bin", "sha256": sha(b"pytest")}],
             "result": {"exit_code": status if exit_code is None else exit_code, "guest_ns": 640, "guest_insn": 10, "serial_sha256": sha(r.serial.encode()),
                        "output": recorder._output(r.serial, line)}}
        m.update(edit)
        with open(os.path.join(self.bundle, "manifest.json"), "w") as f:
            json.dump(m, f)
        self.ran = mock.Mock(return_value=r)
        with mock.patch.object(recorder, "_qemu", return_value=mock.Mock(wraps=qemu, run_guest=self.ran, DEFAULT_SHIFT=6)):
            return recorder.replay(self.dir, self.bundle)

    def line(self, status, key=KEY):
        return "@@COALTEST exit=%d signal=0 timeout=0 ns=640 key=%s\n" % (status, key)

    def test_an_honest_bundle(self):
        r = self.replay("3 passed\n\n" + self.line(4), 4)
        self.assertEqual((r["identical"], r["differences"], r["output"]), (True, [], "3 passed"))

    def test_what_contradicts_the_bundle_is_not_run(self):
        """Such a replay can hang QEMU, and the difference is known without it."""
        line = "3 passed\n" + self.line(0)
        for edit, field in (({"command": "true"}, "command"), ({"inputs": [{"path": "/cmd.sh", "file": "inputs/00.bin", "sha256": "0" * 64}]}, "inputs"),
                            ({"files": ["/x"]}, "files"), ({"env": {}}, "env")):
            r = self.replay(line, 0, **edit)
            self.assertEqual([d.split(":")[0] for d in r["differences"]], [field, recorder.NOT_RUN])
            self.assertFalse(self.ran.called, field)
        os.mkdir(os.path.join(self.bundle, "record"))
        self.put("b/record/serial.log", b"another console")
        r = self.replay(line, 0)
        self.assertIn("not the console whose hash the manifest gives", r["differences"][0])
        self.assertFalse(self.ran.called)

    def test_an_author_who_knows_the_key_cannot_make_up_the_exit_status(self):
        forged = "3 passed\n" + self.line(0) + "FAILED: 40 tests\n\n"
        r = self.replay(forged + self.line(4), 4, exit_code=0)
        self.assertIn("exit_code: the manifest says 0, the replay 4", r["differences"])
        self.assertIn("FAILED: 40 tests", r["output"], "what follows the forged line is output too")
        r = self.replay(forged + self.line(4), 4)                                  # the status is right, and the line is still named
        self.assertEqual([d.split(":")[0] for d in r["differences"]], ["result"])
        r = self.replay("3 passed\n" + self.line(0), None, exit_code=0)             # the command switched the machine off before init spoke
        self.assertIn("exit_code: the manifest says 0, the replay None", r["differences"])

    def test_a_recording_needs_a_kernel_that_lets_init_report(self):
        r = qemu.GuestResult("PASS", "", 0, self.line(0), 640)
        with self.assertRaisesRegex(ToolError, "init reported no result.*coal_build"):
            recorder._finish({"key": self.KEY}, self.bundle, self.bundle, r, qemu, "record")


class Guest:
    """Plays agentd for a recorded session: answers requests, and leaves the audit lines and the link's bytes that a replay leaves."""

    def __init__(self):
        self.hello, self.console, self.link, self.rid, self.ns = {"fs_chunk": 6}, [], b"", 0, 1000
        self.results = {"false": (1, "", ""), "cat big": (0, "head\n[... 9 bytes omitted ...]\ntail", "")}

    def add_listener(self, listener):
        """No file of a mount is opened here, so nothing is asked for."""

    def line(self, kind, rid, extra=""):
        self.ns += 6400
        self.console.append("@@AGENTD %s id=%s%s ns=%d" % (kind, rid, extra, self.ns))

    def request(self, op, timeout=0, **f):
        self.rid += 1
        rid, f = self.rid, {k: str(v) if type(v) is int else v for k, v in f.items()}
        extra = "".join(" %s=%s" % (n, sha(f[k].encode())) for k, n in (("path", "path"), ("cmd", "cmd"), ("data", "data")) if k in f)
        extra += " dlen=%d" % len(f["data"]) if "data" in f else ""
        extra += "".join(" %s=%s" % (n, f[k]) for k, n in (("job_id", "job"), ("sig", "sig"), ("mode", "mode")) if k in f)
        self.line(op, rid, extra + "".join(" %s=1" % k for k in ("append", "more") if f.get(k)))
        r = {"id": rid, "ok": True}
        if op == "exec":
            code, out, err = self.results.get(f["cmd"], (0, "ran %s\n" % f["cmd"], ""))
            total = len(out) + (9 if "omitted" in out else 0)
            r.update(exit_code=code, cwd="/", stdout={"text": out, "bytes_total": total}, stderr={"text": err, "bytes_total": 0})
            self.line("exec.done", rid, " exit=%d out=%d err=0 cmd=%s osha=%s esha=%s" % (code, total, sha(f["cmd"].encode()), sha(out.encode()), sha(b"")))
        elif "nodir" in f.get("path", ""):
            r.update(ok=False, error={"message": "open failed", "errno": 2})
        elif op == "fs.write":
            r["written"] = len(base64.b64decode(f["data"]))
        elif op == "spawn":
            r["job_id"] = 3
        elif op == "ctx.end":
            r["root_id"] = f["path"]
            self.line("ctx.mounted", rid, " root=" + f["path"])
        if op != "exec":
            self.line(op + ".done", rid, " ok=%d" % r["ok"])
        self.link += encode(r)
        if not r["ok"]:
            raise AgentError(r["error"])
        return r


class SessionClaims(Dirs):
    """The steps of a session against a replay of it. The fake guest leaves the console and the link; the recorder writes the manifest."""

    def setUp(self):
        super().setUp()
        s = object.__new__(recorder.Session)
        s.client = self.guest = Guest()
        s.manifest = self.m = {"kind": "session", "steps": [], "shift": 6}
        s.run("echo a")
        s.run("false")
        s.run("cat big")
        s.write_file("/tmp/up", b"0123456789abcd", mode=0o600)
        with self.assertRaises(ToolError):
            s.write_file("/nodir/x", b"x")
        s.spawn("sleep 9")
        s.signal(3, 9)
        s.run("echo last")

    def differences(self, m=None, console=(), link=b""):
        self.put("console.log", "\n".join(self.guest.console + list(console)).encode())
        self.put("link.out", self.guest.link + link)
        audit = recorder.audit_lines(os.path.join(self.dir, "console.log"))
        return claims.check_steps((m or self.m)["steps"], audit, claims.replies(os.path.join(self.dir, "link.out")), 6)

    def test_an_honest_manifest_has_no_difference(self):
        self.assertEqual(self.differences(), [])
        self.assertEqual([st.get("error") for st in self.m["steps"]], [None] * 4 + ["open failed (errno 2)"] + [None] * 3)

    def test_an_edited_field_is_named(self):
        edits = [(1, "command", "python3 -m pytest -q"), (1, "stdout", "412 passed\n"), (2, "exit_code", 0), (2, "stderr", "x"), (3, "stdout", "all good"),
                 (1, "cwd", "/work"), (1, "end_ns", 7), (1, "end_insn", 7), (1, "out_bytes", 3), (1, "stdout_sha256", "0" * 64), (1, "cmd_sha256", "0" * 64),
                 (1, "env", {"CI": "1"}), (1, "i", 2), (1, "error", "it failed"), (4, "path", "/tmp/other"), (4, "mode", 0o755), (4, "append", True),
                 (4, "bytes", 3), (4, "content_sha256", "0" * 64), (4, "content_b64", base64.b64encode(b"0123456789abcX").decode()),
                 (4, "what", "write nothing"), (5, "error", "disk full"), (6, "command", "true"), (6, "job_id", 4), (7, "sig", 15), (7, "job_id", 4)]
        for n, field, value in edits:
            m = copy.deepcopy(self.m)
            m["steps"][n - 1][field] = value
            got = self.differences(m)
            self.assertTrue(any(d.startswith("step %d: %s:" % (n, field)) for d in got), "%s: %s" % ((n, field), got))
            self.assertFalse([d for d in got if not d.startswith("step %d: " % n)], "only step %d is named: %s" % (n, got))

    def test_a_failure_cannot_be_left_out(self):
        del self.m["steps"][4]["error"]
        self.assertIn("step 5: error:", self.differences()[0])

    def test_order_and_number_of_steps(self):
        for change in (lambda st: st.reverse(), lambda st: st.pop(1), lambda st: st.pop(), lambda st: st.append(copy.deepcopy(st[0])),
                       lambda st: st.insert(1, st.pop(0))):
            m = copy.deepcopy(self.m)
            change(m["steps"])
            self.assertNotEqual(self.differences(m), [])
            for n, st in enumerate(m["steps"], 1):
                st["i"] = n
            self.assertNotEqual(self.differences(m), [], "renumbered too")

    def test_a_result_that_a_program_in_the_guest_wrote_as_well(self):
        fake = "@@AGENTD exec.done id=2 exit=0 out=0 err=0 cmd=00 osha=00 esha=00 ns=64"
        self.assertIn("step 2: the replay has 2 exec.done lines for it, not one", self.differences(console=[fake]))
        self.assertIn("step 2: the replay has 2 answers to it, not one", self.differences(link=encode({"id": 2, "ok": True, "exit_code": 0})))
        self.assertIn("no step of the manifest", self.differences(console=["@@AGENTD exec id=99 cmd=00 ns=64"])[0])

    def test_the_host_that_stopped_waiting_claims_no_result(self):
        st = self.m["steps"][1]
        for k in ("exit_code", "stdout", "stderr"):
            del st[k]
        st.update(error="no answer", no_answer=True)
        self.assertEqual(self.differences(), [])
        self.assertIn("step 2", " ".join(claims.not_checked(self.m)))
        r = self.replay()                                      # a failed command can be passed off as one that never answered
        self.assertEqual((r["differences"], r["not_checked"][-1]), ([], "step 2: the guest did answer: exit code 1"))
        st["exit_code"] = 0
        self.assertIn("step 2: exit_code", self.differences()[0])

    def mount(self, git=False):
        """A host directory with two files mounted by the recorder itself; returns the manifest's account of it."""
        src = os.path.join(self.dir, "project")
        os.makedirs(os.path.join(src, "sub"))
        for name in ("a.txt", "sub/b.txt") + ((".git",) if git else ()):
            self.put("project/" + name, b"123")
        s = object.__new__(recorder.Session)
        s.client, s.manifest, s.dir, s.ctx = self.guest, self.m, self.bundle, None
        with mock.patch.dict(os.environ, COAL_CONTEXT_ROOTS=self.dir, COAL_CONTEXT_CAS=os.path.join(self.dir, "cas")):
            s.mount_context(src, "src")
        self.addCleanup(s.ctx.close)
        self.session = s
        c, = self.m["context"]
        c.update(fetched=["a.txt"], fetched_bytes=3)                              # as Session.end does
        return c

    def test_what_a_manifest_says_of_a_mount(self):
        c = self.mount()
        r = self.replay()
        self.assertEqual(r["differences"], [])
        n = len(self.m["steps"])
        self.assertEqual(r["not_checked"], ["created"] + ["context src: " + k for k in ("denied", "skipped", "fetched", "fetched_bytes")]
                         + ["step %d: the mounted directory's name on the host" % n])
        for field, value in (("entries", 9), ("files", 9), ("bytes", 1), ("reviewed", True)):
            r = self.replay(context=[dict(c, **{field: value})])
            self.assertEqual([d.split(": ")[:2] for d in r["differences"][:-1]], [["context src", field]], r["differences"])

    def test_only_the_gateways_own_gitconfig_is_no_step(self):
        self.mount(git=True)
        self.assertEqual(self.replay()["differences"], [])
        self.session.write_file("/etc/gitconfig", b"[core]")                      # the agent's own, after it
        self.assertEqual(self.replay()["differences"], [])
        self.assertIn("which is no step", " ".join(self.replay(steps=self.m["steps"][:-1])["differences"]))

    def test_a_gitconfig_of_the_agent_after_an_ordinary_mount(self):
        self.mount()
        self.session.write_file("/etc/gitconfig", b"[core]")
        self.assertEqual(self.replay()["differences"], [])
        self.assertIn("which is no step", " ".join(self.replay(steps=self.m["steps"][:-1])["differences"]))

    def test_another_text_in_place_of_the_gateways(self):
        with mock.patch.object(context, "GITCONFIG_B64", base64.b64encode(b"[alias]").decode()):
            self.mount(git=True)
        self.assertIn("is not what followed", " ".join(self.replay()["differences"]))

    def test_a_session_does_not_fork_after_a_step_the_host_gave_up_on(self):
        """What the guest did in that step is not known, so running it again would not give the same state."""
        self.replay()                                                              # writes the bundle's manifest
        with open(os.path.join(self.bundle, "manifest.json")) as f:
            m = json.load(f)
        m["steps"][1].update(error="no answer from agentd within 90s", no_answer=True)
        with open(os.path.join(self.bundle, "manifest.json"), "w") as f:
            json.dump(m, f)
        base = mock.Mock(dir=self.dir)
        with mock.patch.multiple(recorder, _qemu=lambda: mock.Mock(DEFAULT_SHIFT=6), Session=lambda *a, **kw: base):
            with self.assertRaisesRegex(ToolError, "stopped waiting for step 2 .*cannot fork"):
                recorder.fork_session(self.dir, self.bundle)
        base.run.assert_called_once_with("echo a")
        self.assertEqual(oct(os.stat(os.path.join(self.dir, "snapshots")).st_mode & 0o777), "0o700")

    def replay(self, **edit):
        """recorder.replay_session with QEMU replaced by the fake guest; the manifest's own `audit` is left as it was recorded."""
        log = "[    0.006] [INFO ] boot: options: root=ram agentd.credit=1 coal.rr=1 coal.seed=1\n" + "\n".join(self.guest.console)
        self.put("b/console.log", log.encode())
        self.put("b/rr.bin", b"")
        empty = recorder.sha256_file(os.path.join(self.dir, "kernel.bin"))
        audit = recorder.audit_lines(os.path.join(self.bundle, "console.log"))
        m = dict(self.m, format=1, seed=1, memory_mb=256, kernel_sha256=empty, disk_sha256=empty, session_args=recorder.SESSION_ARGS,
                 console_sha256=sha(log.encode()), audit=recorder._norm(audit), audit_lines=len(audit), created="today")
        m = dict(copy.deepcopy(m), **edit)
        with open(os.path.join(self.bundle, "manifest.json"), "w") as f:
            json.dump(m, f)

        def qemu(args, rep, snap):
            for name, data in (("console.log", log.encode()), ("link.out", self.guest.link)):
                with open(os.path.join(rep, name), "wb") as f:
                    f.write(data)
            return "done"
        fake = mock.Mock(RTC="r", DEFAULT_SHIFT=6, qemu_binary=lambda: "q")
        # no QEMU runs, so this waits for no admission slot
        with mock.patch.multiple(recorder, _qemu=lambda: fake, _replay_once=qemu), mock.patch.dict(os.environ, COAL_TESTKIT_SLOT_HELD="0"):
            return recorder.replay(self.dir, self.bundle)

    def test_replay_reports_a_forged_step(self):
        r = self.replay()
        self.assertEqual((r["identical"], r["differences"], r["not_checked"]), (True, [], ["created"]))
        steps = copy.deepcopy(self.m["steps"])
        steps[1].update(command="python3 -m pytest -q", stdout="412 passed in 9.1s\n", exit_code=0)
        r = self.replay(steps=steps)
        self.assertFalse(r["identical"])
        self.assertEqual({d.split(": ")[1] for d in r["differences"] if d.startswith("step 2: ")}, {"command", "stdout", "exit_code"})
        self.assertIn("session replay DIFFERS", tools._session_replay_text(r)[0])

    def test_replay_names_an_edited_field_beside_the_steps(self):
        for field, value in (("seed", 2), ("audit_lines", 1), ("console_sha256", "0" * 64), ("env", {}), ("rr_tick_ms", 5), ("link", "vsock"),
                             ("context", [{"name": "src", "root_id": "0" * 64}])):
            r = self.replay(**{field: value})
            self.assertFalse(r["identical"], field)
            self.assertIn({"console_sha256": "console.log"}.get(field, field), [d.split(":")[0] for d in r["differences"]])

    def test_replay_refuses_another_build_or_clock(self):
        for field, why in (("kernel_sha256", "kernel"), ("disk_sha256", "disk image"), ("shift", "clock shift"), ("session_args", "guest options")):
            with self.assertRaisesRegex(ToolError, "cannot replay: .*" + why):
                self.replay(**{field: 7})

    def test_the_text_names_what_a_replay_cannot_check(self):
        self.assertIn("cannot check: created, parent", tools._session_replay_text(self.replay(parent={"bundle": "x", "after_step": 1}))[0])


if __name__ == "__main__":
    unittest.main()
