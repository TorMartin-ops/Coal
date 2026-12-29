"""vmfork host-side helpers that need no QEMU: the sweep of abandoned work directories, and the LD_PRELOAD shim."""
import base64
import os
import queue
import shlex
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import types
import unittest
import warnings
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from coal_gateway import context, frames, machine, vmfork  # noqa: E402


class Sweep(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp(prefix="vmfork-test-")

    def tearDown(self):
        subprocess.run(["rm", "-rf", self.root])

    @staticmethod
    def write(path, text):
        with open(path, "w") as f:
            f.write(text)

    def make(self, name, owner=None, age=0):
        d = os.path.join(self.root, name)
        os.mkdir(d)
        self.write(os.path.join(d, "ram"), "x")
        if owner is not None:
            self.write(os.path.join(d, vmfork.OWNER), owner)
        if age:
            t = time.time() - age
            os.utime(d, (t, t))
        return d

    def test_directory_of_a_dead_gateway_is_removed_and_a_live_one_kept(self):
        p = subprocess.Popen(["sleep", "0"])
        p.wait()
        dead = self.make("coal-mcp-dead", "%d %s\n" % (p.pid, "1"))
        live = self.make("coal-mcp-live", "%d %s\n" % (os.getpid(), vmfork._starttime(os.getpid())))
        reused = self.make("coal-fork1-reused", "%d %s\n" % (os.getpid(), "1"))      # same pid, different process
        other = self.make("unrelated", "1 1\n")
        self.assertEqual(vmfork.sweep_stale(self.root), 2)
        self.assertFalse(os.path.exists(dead))
        self.assertFalse(os.path.exists(reused))
        self.assertTrue(os.path.exists(live))
        self.assertTrue(os.path.exists(other))

    def test_a_directory_without_a_stamp_gets_ten_minutes(self):
        fresh = self.make("coal-mcp-fresh")
        old = self.make("coal-mcp-old", age=3600)
        self.assertEqual(vmfork.sweep_stale(self.root), 1)
        self.assertTrue(os.path.exists(fresh))
        self.assertFalse(os.path.exists(old))

    def test_a_qemu_left_running_from_it_is_killed(self):
        d = self.make("coal-fork2-orphan", "999999999 1\n")
        p = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(300)", d])    # the work directory is in its command line
        self.write(os.path.join(d, "qemu.pid"), "%d\n" % p.pid)
        end = time.monotonic() + 10
        while time.monotonic() < end:
            with open("/proc/%d/cmdline" % p.pid, "rb") as f:
                if d.encode() in f.read():
                    break
            time.sleep(0.01)                                      # until the new process has exec'd
        self.assertEqual(vmfork.sweep_stale(self.root), 1)
        self.assertEqual(p.wait(timeout=5), -9)

    def test_a_pid_that_is_not_ours_is_not_killed(self):
        d = self.make("coal-fork3-stale", "999999999 1\n")
        p = subprocess.Popen(["sleep", "300"])                   # unrelated: no work directory in its command line
        self.write(os.path.join(d, "qemu.pid"), "%d\n" % p.pid)
        vmfork.sweep_stale(self.root)
        self.assertIsNone(p.poll())
        p.kill()
        p.wait()


class Child(unittest.TestCase):
    def test_a_child_that_does_not_load_is_ended(self):
        d = tempfile.mkdtemp(prefix="coal-child-")
        self.addCleanup(shutil.rmtree, d, True)
        proc = subprocess.Popen(["sleep", "300"])
        self.addCleanup(proc.wait)
        self.addCleanup(proc.kill)
        child = mock.Mock(proc=proc, workdir=d, children={}, keep_dirs=[])
        with mock.patch.multiple(vmfork, spawn_child=lambda *a: child, load_child=mock.Mock(side_effect=vmfork.ToolError("no state"))):
            with self.assertRaisesRegex(vmfork.ToolError, "no state"):
                vmfork.start_child(None, None, 0)
        self.assertIsNotNone(proc.returncode, "its QEMU still runs")
        self.assertFalse(os.path.exists(d), "its memory and disk are still there")


class End(unittest.TestCase):
    def test_a_copy_that_ends_leaves_no_open_pipe(self):
        p = subprocess.Popen(["sh", "-c", "echo last words >&2; exec sleep 300"], stderr=subprocess.PIPE)
        lines = []
        reader = threading.Thread(target=machine._drain, args=(p.stderr, lines), daemon=True)
        reader.start()
        while not lines:
            time.sleep(0.01)
        vmfork._end(types.SimpleNamespace(ctx=None, agent=None, proc=p, workdir=None, stderr_thread=reader))
        self.assertTrue(p.stderr.closed)
        self.assertEqual(lines, ["last words"])


class Uris(unittest.TestCase):
    def test_paths_in_a_migration_uri_are_quoted(self):
        """QEMU gives them to a shell, and the build directory is part of them."""
        d = tempfile.mkdtemp(prefix="coal it's $(touch x) ")
        self.addCleanup(shutil.rmtree, d, True)
        for n in ("qmp.sock", "com2.sock"):
            open(os.path.join(d, n), "w").close()
        uris = []

        def cmd(name, **kw):
            if "uri" in kw:
                uris.append(kw["uri"])
            return {"status": "completed"}
        vm = mock.Mock(forkable=True, workdir=d, disk_file="d", memory_mb=1, link_file="com2.sock", fork_t0=0, ram_private=True)
        with mock.patch.object(vmfork, "Qmp", lambda path: mock.Mock(cmd=cmd)), mock.patch.object(vmfork, "AgentClient"), \
                mock.patch("coal_gateway.machine.holds_back"):
            frozen = vmfork.freeze(vm, "t")
            vmfork.load_child(frozen, vm)
        self.assertEqual([shlex.split(u[len("exec:"):]) for u in uris], [["cat", ">", frozen.state], ["cat", frozen.state]])
STARTS = """
import subprocess, sys, threading, time
sys.path.insert(0, sys.argv[1])
from coal_gateway import machine, mcp, tasks, tools
got = []
def boot(call, a):
    got.append(getattr(machine, "start_process", subprocess.Popen)(["sleep", "300"], preexec_fn=machine.qemu_child_setup(False)))
    return "booted"
tools.BY_NAME["coal_boot"].fn = boot
gw = mcp.Gateway(type("M", (), {"agent": None, "workspace_id": "ws", "children": {}})(), type("L", (), {"record": lambda *a, **k: None})(), {})
meta = {mcp.META_CAPS: {"extensions": {tasks.EXTENSION: {}}}}
r = gw.handle({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "coal_boot", "arguments": {}, "_meta": meta}})["result"]
while gw.tasks.get(r["taskId"])["status"] == "working" or any(t.name.endswith("(_run)") and t.name.startswith("Thread-") for t in threading.enumerate()):
    time.sleep(0.01)
time.sleep(0.3)
print(got[0].pid, got[0].poll(), flush=True)
sys.stdin.read()
"""


class StartProcess(unittest.TestCase):
    def test_a_vm_outlives_the_task_that_started_it_but_not_the_gateway(self):
        p = subprocess.Popen([sys.executable, "-c", STARTS, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")],
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        pid, state = p.stdout.readline().split()
        self.assertEqual(state, "None", "the VM died with the task's thread")
        p.kill()
        p.communicate()
        end = time.monotonic() + 5
        while time.monotonic() < end and vmfork._starttime(int(pid)) is not None:
            time.sleep(0.01)
        self.assertIsNone(vmfork._starttime(int(pid)), "the VM outlived the gateway")

    def test_errors_reach_the_caller_and_a_forked_gateway_has_its_own_starter(self):
        from coal_gateway import machine
        with self.assertRaises(FileNotFoundError):
            machine.start_process(["/no/such/program"])
        r, w = os.pipe()
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", DeprecationWarning)  # "multi-threaded": that is the case under test
            child = os.fork()
        if child == 0:                                           # as shared.py does; the starter's thread is not in the copy
            p = machine.start_process(["true"])
            os.write(w, b"ok" if p.wait() == 0 else b"no")
            os._exit(0)
        os.close(w)
        with os.fdopen(r, "rb") as f:
            self.assertEqual(f.read(), b"ok")
        os.waitpid(child, 0)


class FakeQmp:
    """QEMU's QMP socket as far as a fork uses it; `ran` lists the commands of all connections."""

    ran = []

    def __init__(self, path, timeout=30.0):
        self.status = {}

    def cmd(self, name, **args):
        self.ran.append(name)
        if name == "migrate":
            with open(args["uri"].split("> ")[1], "w") as f:
                f.write("state")
        return {"status": "completed"} if name == "query-migrate" else {"status": "running"}

    def close(self):
        pass


class FakeForks(unittest.TestCase):
    """A machine whose QEMU is played by FakeQmp."""

    def setUp(self):
        from coal_gateway.machine import Machine
        self.root = tempfile.mkdtemp(prefix="vmfork-fail-")
        self.addCleanup(shutil.rmtree, self.root, True)
        wd = os.path.join(self.root, "coal-mcp-x")
        os.mkdir(wd)
        with open(os.path.join(wd, "ram"), "w") as f:
            f.write("ram")
        m = self.m = Machine(attach=None)
        m.build_dir, m.workdir, m.forkable, m.disk_file, m.qemu_cmd = self.root, wd, True, os.path.join(wd, "top0.qcow2"), ["qemu"]
        m.running = lambda: True
        m.agent = mock.Mock()
        FakeQmp.ran = []
        for name, value in (("Qmp", FakeQmp), ("fork_root", lambda: self.root), ("make_overlay", lambda *a, **k: None),
                            ("shim_env", lambda *a: None)):
            p = mock.patch.object(vmfork, name, value)
            p.start()
            self.addCleanup(p.stop)
    def answering(self):
        """Children that start (a process that sleeps, with the sockets of a QEMU) and whose agentd answers."""
        def overlay(base, top, base_format="raw"):
            for name in ("qmp.sock", self.m.link_file):
                open(os.path.join(os.path.dirname(top), name), "w").close()

        class Client(vmfork.AgentClient):
            def wait_ready(self, timeout, alive=None):
                return True

            def request(self, op, timeout=15.0, cancel=None, **fields):
                self.sent = getattr(self, "sent", []) + [(op, fields)]
                return {"job_id": 7}
        self.m.agent = Client(None)
        self.m.qemu_cmd = [sys.executable, "-c", "import time; time.sleep(300)"]
        for name, value in (("make_overlay", overlay), ("AgentClient", Client), ("check_private", lambda pid, ram: None)):  # a sleep maps no RAM
            p = mock.patch.object(vmfork, name, value)
            p.start()
            self.addCleanup(p.stop)
        self.addCleanup(lambda: [vmfork._kill(c) for c in self.m.children.values()])


class FailedFork(FakeForks):
    """A fork that fails must leave the VM running, with no branch and nothing left in /dev/shm."""

    def files(self):
        return sorted(os.path.join(d, f) for d, dirs, names in os.walk(self.root) for f in dirs + names if f != "workspace_id")

    def setUp(self):
        super().setUp()
        self.before = self.files()

    def runs(self):
        return FakeQmp.ran.count("cont") >= FakeQmp.ran.count("stop") and FakeQmp.ran[-1] == "cont"

    def check_whole(self):
        self.assertTrue(self.runs(), "the VM stays paused: %s" % FakeQmp.ran)
        self.assertIsNone(self.m.branch)
        self.assertEqual(self.files(), self.before)

    def test_no_room_for_the_copy_of_the_memory(self):
        full = subprocess.CompletedProcess([], 1, "", "cp: error writing 'ram': No space left on device")

        def cp(cmd, check=False, **kw):
            with open(cmd[-1], "w") as f:
                f.write("half")
            if check:                                            # as subprocess.run does
                raise subprocess.CalledProcessError(1, cmd)
            return full
        with mock.patch.object(vmfork.subprocess, "run", cp), self.assertRaises(Exception) as e:
            vmfork.fork(self.m, 2)
        self.check_whole()
        self.assertIsInstance(e.exception, vmfork.ToolError)     # a tool result, not an internal error of the server
        self.assertIn("No space left", str(e.exception))

    def test_a_child_that_cannot_be_started(self):
        for paused in (True, False):
            with self.subTest(pause_parent=paused), self.assertRaises(FileNotFoundError):
                self.m.qemu_cmd = ["/no/such/qemu"]
                vmfork.fork(self.m, 2, pause_parent=paused)
            self.check_whole()

    def test_a_child_that_does_not_answer(self):
        self.m.qemu_cmd = [shutil.which("true")]                 # it starts and ends at once
        for paused in (True, False):
            with self.subTest(pause_parent=paused), self.assertRaises(vmfork.ToolError):
                vmfork.fork(self.m, 2, pause_parent=paused)
            self.check_whole()


class Link:
    """agentd's end of a link: it answers every request, and lists the operations in FakeQmp.ran, between the commands to QEMU."""

    def __init__(self):
        self.answers, self.decoder, self.on = queue.Queue(), frames.Decoder(), {}

    def connect(self, timeout):
        pass

    def close(self):
        self.answers.put(b"")

    def recv(self):
        return self.answers.get()

    def send(self, data):
        for msg in self.decoder.feed(data):
            FakeQmp.ran.append(msg["op"])
            self.on.get(msg["op"], lambda: None)()
            self.answers.put(frames.encode({"id": msg["id"], "ok": True}))


class FreezeAndSenders(FakeForks):
    def test_nothing_is_sent_between_the_sync_and_the_end_of_the_freeze(self):
        link = Link()
        agent = self.m.agent = vmfork.AgentClient(link)
        self.addCleanup(agent.close)
        senders = []

        def another_thread_sends():
            t = threading.Thread(target=agent.send, args=("fs.write",))
            t.start()
            senders.append(t)
            time.sleep(0.2)
        link.on["exec"] = another_thread_sends                   # the sync has arrived and is not answered yet
        vmfork.freeze(self.m, "t", keep_running=True)
        senders[0].join(10)
        ran = FakeQmp.ran
        self.assertLess(ran.index("cont"), ran.index("fs.write"), ran)

    def test_a_vm_that_takes_nothing_is_not_frozen(self):
        self.m.agent = vmfork.AgentClient(Link())
        self.addCleanup(self.m.agent.close)
        stuck, free = threading.Event(), threading.Event()

        def sender():
            with self.m.agent.wlock:
                stuck.set()
                free.wait(30)
        t = threading.Thread(target=sender)
        t.start()
        stuck.wait(10)
        with mock.patch.object(vmfork, "scaled", lambda s: 0.1), self.assertRaisesRegex(vmfork.ToolError, "cannot be copied now"):
            vmfork.freeze(self.m, "t")
        free.set()
        t.join()
        self.assertEqual(FakeQmp.ran, [])


class Fork(FakeForks):
    def test_job_handles_hold_in_the_copies_and_after_a_commit(self):
        from coal_gateway import tools
        self.answering()
        job = tools.job_handle(tools.Call(self.m, "r"), 7)
        vmfork.fork(self.m, 1)
        child = list(self.m.children.values())[0]
        vmfork.fork(child, 1)
        for m in (child, list(child.children.values())[0]):
            self.assertEqual(tools.job_number(tools.Call(m, "r"), job), 7)
        self.m.proc = None
        vmfork.commit(self.m, child.workspace_id)
        self.assertEqual(tools.job_number(tools.Call(self.m, "r"), job), 7)
        self.m.agent._dispatch({"event": "hello"})               # the VM starts again: the job is gone
        with self.assertRaisesRegex(vmfork.ToolError, "earlier boot"):
            tools.job_number(tools.Call(self.m, "r"), job)
        self.end()

    def test_a_job_handle_never_names_another_job(self):
        """agentd numbers the jobs of every copy from where the copy began, so the first job after a fork has the same number in all of them."""
        from coal_gateway import tools
        self.answering()
        call = lambda m: tools.Call(m, "r")                      # noqa: E731
        old = tools.job_handle(call(self.m), 4)
        vmfork.fork(self.m, 2)
        vms = [self.m] + list(self.m.children.values())
        handles = [tools.job_handle(call(m), 5) for m in vms]
        self.assertEqual(len(set(handles)), 3, handles)
        for i, m in enumerate(vms):
            self.assertEqual(tools.job_number(call(m), old), 4)
            for k, h in enumerate(handles):
                if i == k:
                    self.assertEqual(tools.job_number(call(m), h), 5)
                else:
                    with self.assertRaisesRegex(vmfork.ToolError, "another copy"):
                        tools.job_number(call(m), h)
        with self.assertRaises(vmfork.ToolError):
            tools.job_number(call(type("M", (), {"need_agent": lambda self: vmfork.AgentClient(None)})()), old)      # the next coal_boot

    def end(self):
        """Ends the VM that a commit left as the main one."""
        proc = self.m.proc
        self.m.agent.close()
        proc.kill()
        proc.wait()
        proc.stderr.close()

    def test_a_copy_that_its_own_fork_paused_runs_on_when_it_is_committed(self):
        self.answering()
        vmfork.fork(self.m, 2)
        child = list(self.m.children.values())[0]
        vmfork.fork(child, 1, pause_parent=True)
        grand = list(child.children.values())[0].proc
        FakeQmp.ran.clear()
        self.m.proc = None
        vmfork.commit(self.m, child.workspace_id)
        self.assertEqual(FakeQmp.ran, ["cont"], "the VM stays paused")
        self.assertIsNotNone(grand.poll(), "a copy of the copy still runs")
        self.end()

    def test_a_copy_that_cannot_go_on_is_not_committed(self):
        self.answering()
        vmfork.fork(self.m, 2)
        child, other = self.m.children.values()
        vmfork.fork(child, 1, pause_parent=True)
        with mock.patch.object(vmfork, "resume", side_effect=vmfork.ToolError("no answer")), self.assertRaisesRegex(vmfork.ToolError, "no answer"):
            vmfork.commit(self.m, child.workspace_id)
        self.assertEqual(list(self.m.children.values()), [child, other])
        self.assertIsNone(other.proc.poll(), "the other copy was ended")

    def end_during_an_inner_fork(self, end):
        """Forks a copy, calls end(copy) while a fork inside the copy is half done, and returns the inner fork's VMs and the copy."""
        self.answering()
        self.m.fork(1)
        child = list(self.m.children.values())[0]
        load, spawn, loading, inner = vmfork.load_child, vmfork.spawn_child, threading.Event(), []

        def spawned(*a, **kw):
            inner.append(spawn(*a, **kw))
            return inner[-1]

        def slow(frozen, c):
            loading.set()
            time.sleep(0.4)
            return load(frozen, c)

        def forks():
            try:
                child.fork(2)
            except vmfork.ToolError:
                pass
        with mock.patch.multiple(vmfork, load_child=slow, spawn_child=spawned):
            t = threading.Thread(target=forks)
            t.start()
            loading.wait(10)
            end(child)
            t.join()
        self.assertEqual(len(inner), 2)
        for c in inner:
            if c.proc is not None:
                self.addCleanup(vmfork._kill, c)
        return inner, child

    def test_an_abort_during_an_inner_fork_leaves_no_vm(self):
        inner, child = self.end_during_an_inner_fork(lambda child: self.m.branch_abort())
        self.assertEqual([c.proc for c in inner + [child]], [None] * 3, "VMs that no workspace_id reaches still run")
        for start in (lambda: child.fork(1), child.boot, child.need_agent):
            with self.assertRaisesRegex(vmfork.ToolError, "has ended"):
                start()                                          # a call that had waited for the abort

    def test_a_commit_during_an_inner_fork_leaves_no_vm(self):
        def commit(child):
            self.m.proc = None
            self.m.branch_commit(child.workspace_id)
        inner, child = self.end_during_an_inner_fork(commit)
        self.assertEqual([c.proc for c in inner], [None] * 2, "VMs that no workspace_id reaches still run")
        self.assertIsNone(self.m.proc.poll(), "the kept copy was ended")
        with self.assertRaisesRegex(vmfork.ToolError, "has ended"):
            child.fork(1)
        self.end()

    def test_an_apply_after_the_freeze_is_not_in_the_copy(self):
        """The copy has the files from before it. With the new base it would show them as edits, and an apply would undo the parent's."""
        self.answering()
        ctx = self.m.ctx = context.ContextMounts(self.m.agent, roots=[self.root], cas=os.path.join(self.root, "cas"))
        ctx.mounts["proj"] = context.Mount("proj", self.root, {"entries": []}, ctx.cas)
        ctx.mounts["proj"].base["before.txt"] = None
        load = vmfork.load_child

        def late(frozen, c):                                     # the parent runs on and applies while the copy loads
            ctx.mounts["proj"].base["after.txt"] = None
            ctx.writebacks.append("after")
            return load(frozen, c)
        with mock.patch.object(vmfork, "load_child", late):
            vmfork.fork(self.m, 1)
        copy = list(self.m.children.values())[0].ctx
        self.assertEqual((copy.mounts["proj"].base, copy.writebacks), ({"before.txt": None}, []))

    def test_context_mounts_follow(self):
        self.answering()
        proj, agent = os.path.join(self.root, "proj"), self.m.agent
        os.mkdir(proj)
        with open(os.path.join(proj, "a.txt"), "w") as f:
            f.write("text of a")
        self.m.ctx = context.ContextMounts(agent, roots=[proj], cas=os.path.join(self.root, "cas"))
        manifest = context.scan(proj)
        self.m.ctx.mounts["proj"] = context.Mount("proj", proj, manifest, self.m.ctx.cas)
        vmfork.fork(self.m, 2)
        one, two = self.m.children.values()
        for c in (one, two):
            self.assertIsNotNone(c.ctx, "the copy has no context mounts")
            self.assertIs(c.ctx.client, c.agent)
            self.assertIn(("ctx.resend", {}), c.agent.sent)      # what was on its way when the VM was copied
        one.agent._dispatch({"event": "ctx.need", "mount": "proj", "sha": manifest["entries"][0]["chunks"][0]})
        end = time.monotonic() + 10
        while one.agent.sent[-1][0] != "ctx.data" and time.monotonic() < end:
            time.sleep(0.01)
        self.assertEqual(one.agent.sent[-1], ("ctx.data", {"data": base64.b64encode(b"text of a").decode()}))
        self.assertNotIn("ctx.data", [op for op, _ in agent.sent + two.agent.sent])
        one.ctx.mounts["proj"].base["a.txt"] = None              # an apply from one copy: the others still hold the old file
        self.assertEqual((self.m.ctx.mounts["proj"].base, two.ctx.mounts["proj"].base), ({}, {}))
        self.m.proc = None
        vmfork.commit(self.m, one.workspace_id)
        self.assertIs(self.m.ctx.client, self.m.agent)
        self.assertEqual(self.m.ctx.mounts["proj"].base, {"a.txt": None})
        self.end()


HOLES = """
import ctypes, time, os
c = ctypes.CDLL(None)
c.malloc.restype = ctypes.c_void_p
c.free.argtypes = [ctypes.c_void_p]
def anon():
    with open("/proc/self/smaps_rollup") as f:
        return next(int(l.split()[1]) for l in f if l.startswith("Anonymous:"))
blocks = []
for i in range(400):                                    # 20 MiB in blocks below the mmap threshold, a small one between any two
    p = c.malloc(50000); ctypes.memset(p, 1, 50000); blocks.append(p); c.malloc(64)
for p in blocks:
    c.free(p)
before = anon()
time.sleep(1.5)
print(before, anon(), os.environ.get("COAL_TRIM_MS"))
"""


@unittest.skipUnless(shutil.which("gcc"), "needs gcc")
class Shim(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="coal-shim-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        patch = mock.patch.dict(os.environ, {"XDG_CACHE_HOME": self.dir})
        patch.start()
        self.addCleanup(patch.stop)

    def run_holes(self, **env):
        out = subprocess.run([sys.executable, "-c", HOLES], env=dict(os.environ, LD_PRELOAD=vmfork.shim_path(), **env),
                             capture_output=True, text=True, timeout=60)
        self.assertEqual(out.stderr, "")
        before, after, seen = out.stdout.split()
        return int(before) - int(after), seen

    def test_trims_the_heap_once_when_asked(self):
        freed, seen = self.run_holes(COAL_TRIM_MS="1000")
        self.assertGreater(freed, 15 << 10)
        self.assertEqual(seen, "None", "the programs QEMU starts would trim too")
        self.assertLess(abs(self.run_holes()[0]), 1 << 10)

    def test_which_qemu_gets_it(self):
        self.assertIsNone(vmfork.shim_env("/usr/bin/qemu-system-x86_64"))
        env = vmfork.shim_env("/usr/bin/qemu-system-x86_64", "/dev/shm/x/ram")
        self.assertEqual((env["COAL_PRIVATE_MAP"], "COAL_TRIM_MS" in env), ("/dev/shm/x/ram", False))
        env = vmfork.shim_env("/usr/bin/qemu-system-x86_64-microvm")
        self.assertEqual(("COAL_PRIVATE_MAP" in env, "COAL_TRIM_MS" in env), (False, True))

    def test_without_a_compiler(self):
        with mock.patch.object(vmfork.shutil, "which", lambda name: None):
            self.assertIsNone(vmfork.shim_env("/usr/bin/qemu-system-x86_64-microvm"))       # boots, only without the trim
            with self.assertRaises(vmfork.ToolError):
                vmfork.shim_env("/usr/bin/qemu-system-x86_64", "/ram")
            for old in ("private_map.so", "qemu_shim_2.so", "qemu_shim_4.so"):        # these let a copy punch holes into the RAM file the others read
                open(os.path.join(self.dir, "coal-gateway", old), "w").close()
            with self.assertRaises(vmfork.ToolError):
                vmfork.shim_env("/usr/bin/qemu-system-x86_64", "/ram")

    def test_no_holes_in_the_file_others_read(self):
        code = """import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
for name in ("fallocate64", "fallocate"):
    fd = os.open(sys.argv[1], os.O_RDWR)
    f = getattr(libc, name)
    f.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int64, ctypes.c_int64]
    print(f(fd, 3, 0, 65536), os.pread(fd, 1, 0) == b"x")             # PUNCH_HOLE | KEEP_SIZE
"""
        ram, other = os.path.join(self.dir, "ram"), os.path.join(self.dir, "other")
        for path, whole in ((ram, "True"), (other, "False")):
            with open(path, "wb") as f:
                f.write(b"x" * 65536)
            out = subprocess.run([sys.executable, "-c", code, path], capture_output=True, text=True, timeout=60,
                                 env=dict(os.environ, LD_PRELOAD=vmfork.shim_path(), COAL_PRIVATE_MAP=ram))
            self.assertEqual(out.stdout.split(), ["0", whole, "0", whole], out.stderr)

    def writer(self, path, **env):
        """A program that maps `path` shared, as QEMU does its RAM file, writes to it and waits."""
        code = "import mmap, os, sys; m = mmap.mmap(os.open(sys.argv[1], os.O_RDWR), 65536); m[0:3] = b'new'; print(1, flush=True); sys.stdin.read()"
        p = subprocess.Popen([sys.executable, "-c", code, path], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                             env=dict(os.environ, **env))
        self.addCleanup(p.wait)
        self.addCleanup(p.stdin.close)
        self.addCleanup(p.stdout.close)
        self.assertEqual(p.stdout.readline(), b"1\n")
        return p.pid

    def ram_behind_a_link(self):
        os.mkdir(os.path.join(self.dir, "real"))
        os.symlink("real", os.path.join(self.dir, "link"))
        ram = os.path.join(self.dir, "link", "ram")
        with open(ram, "wb") as f:
            f.write(b"x" * 65536)
        return ram

    def test_the_file_is_private_also_when_its_path_has_a_link(self):
        ram = self.ram_behind_a_link()
        pid = self.writer(ram, LD_PRELOAD=vmfork.shim_path(), COAL_PRIVATE_MAP=ram)
        with open(ram, "rb") as f:
            self.assertEqual(f.read(3), b"xxx", "the program wrote into the file that others read")
        vmfork.check_private(pid, ram)

    def test_a_vm_without_the_shim_is_refused(self):
        ram = self.ram_behind_a_link()
        pid = self.writer(ram, LD_PRELOAD="/no such/shim.so", COAL_PRIVATE_MAP=ram)
        with self.assertRaisesRegex(vmfork.ToolError, "does not map .* copy-on-write.*XDG_CACHE_HOME"):
            vmfork.check_private(pid, ram)
        with self.assertRaisesRegex(vmfork.ToolError, "does not map"):              # one that does not map it at all
            vmfork.check_private(os.getpid(), ram)

    def test_a_file_of_another_device_with_the_same_number_is_not_the_memory(self):
        vmfork.shim_path()                                       # built before open() is replaced: the message names it
        ram = self.ram_behind_a_link()
        st = os.stat(ram)
        dev, other = "%02x:%02x" % (os.major(st.st_dev), os.minor(st.st_dev)), "00:0f"
        line = "7f00-7f01 rw-%s 00000000 %s %d %s\n"
        good = line % ("p", dev, st.st_ino, "/x") + line % ("s", other, st.st_ino, "anon_inode:kvm-vcpu:0")
        for maps, fine in ((good, True), (good + line % ("s", dev, st.st_ino, "/x"), False), (line % ("s", other, 1, os.path.realpath(ram)), False),
                           (line % ("p", other, 1, os.path.realpath(ram)), True)):
            with mock.patch("builtins.open", mock.mock_open(read_data=maps)), self.subTest(maps=maps):
                if fine:
                    vmfork.check_private(1, ram)
                else:
                    with self.assertRaisesRegex(vmfork.ToolError, "does not map"):
                        vmfork.check_private(1, ram)

    def test_a_child_is_checked_before_it_gets_its_state(self):
        ram, said = self.ram_behind_a_link(), []
        proc = mock.Mock(pid=self.writer(ram), poll=lambda: None)
        child = mock.Mock(workdir=self.dir, link_file="link", proc=proc, fork_t0=0)
        open(os.path.join(self.dir, "qmp.sock"), "w").close()
        qmp = mock.Mock(cmd=lambda name, **kw: said.append(name))
        with mock.patch.object(vmfork, "Qmp", lambda path: qmp), self.assertRaisesRegex(vmfork.ToolError, "does not map"):
            vmfork.load_child(vmfork.Frozen("state", ram, "disk", True, 1, self.dir), child)
        self.assertEqual(said, [])

    def test_a_hole_in_the_file_costs_one_page_not_two(self):
        code = """import ctypes, mmap, os, re, sys
MB = 1 << 20
libc = ctypes.CDLL(None, use_errno=True)
libc.mmap.restype = ctypes.c_void_p
libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int64]
libc.madvise.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
fd = os.open(sys.argv[1], os.O_RDWR)
os.lseek(fd, 5, 0)
for off in (0, 3 * MB):                                 # the file: 1 MiB of a, a hole, 1 MiB of b at 8, a hole to 32
    size = 32 * MB - off
    p = libc.mmap(None, size, 3, mmap.MAP_SHARED, fd, off)
    m = (ctypes.c_char * size).from_address(p)
    whole = m.raw == open(sys.argv[1], "rb").read()[off:]
    print("same", whole, os.lseek(fd, 0, 1) == 5)
    print("huge", libc.madvise(p, size, 14), any("hg" in l for l in open("/proc/self/smaps") if l.startswith("VmFlags")))
    ctypes.memset(p, 0x7a, size)
    print("written", m.raw == b"z" * size)
    print("dropped", libc.madvise(p, size, 4), m.raw == open(sys.argv[1], "rb").read()[off:])      # MADV_DONTNEED, as for freed pages
"""
        ram = os.path.join("/dev/shm" if os.path.isdir("/dev/shm") else self.dir, "coal-shim-ram-%d" % os.getpid())
        self.addCleanup(os.unlink, ram)
        with open(ram, "wb") as f:
            f.write(b"a" * (1 << 20))
            f.seek(8 << 20)
            f.write(b"b" * (1 << 20))
            f.truncate(32 << 20)
        out = subprocess.run([sys.executable, "-c", code, ram], capture_output=True, text=True, timeout=60,
                             env=dict(os.environ, LD_PRELOAD=vmfork.shim_path(), COAL_PRIVATE_MAP=ram))
        self.assertEqual(out.stdout.splitlines(), ["same True True", "huge 0 False", "written True", "dropped 0 True"] * 2, out.stderr)
        self.assertEqual(os.stat(ram).st_blocks * 512, 2 << 20, "the holes of the file the others read were filled")


if __name__ == "__main__":
    unittest.main()
