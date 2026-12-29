#!/usr/bin/env python3
"""coal_fork through the MCP dispatcher (tools/call, as tasks), with what an agent has going when it forks: a background job, a
mounted host directory and a file of it that is still on its way.

    mcp_vmfork_test.py --build-dir BUILD

The gateway runs in this process, so the test can hold back a chunk and make a fork fail. Output lines "ok <name>" are what the testkit
counts."""
import argparse
import base64
import hashlib
import os
import shutil
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "coal-gateway"))
from coal_gateway import mcp, tasks, vmfork                # noqa: E402
from coal_gateway.machine import Machine                   # noqa: E402
from coal_gateway.runlog import RunLog                     # noqa: E402

META = {mcp.META_CAPS: {"extensions": {tasks.EXTENSION: {}}}}
failures = []


def check(name, cond, detail=""):
    print(("ok " if cond else "FAIL ") + name + ("" if cond else " " + str(detail)[:600]), flush=True)
    if not cond:
        failures.append(name)
    return cond


class Client:
    """Calls tools as a client that announces the tasks extension: what may run as a task does."""

    def __init__(self, machine, logs):
        self.gw = mcp.Gateway(machine, RunLog(logs, lambda: machine.workspace_id), {"name": "coal", "version": "0"})

    def rpc(self, method, params):
        return self.gw.handle({"jsonrpc": "2.0", "id": 1, "method": method, "params": params})["result"]

    def tool(self, tool, /, **args):
        """(is error, text, structured content)"""
        r = self.rpc("tools/call", {"name": tool, "arguments": args, "_meta": META})
        while r.get("taskId"):
            t = self.rpc("tasks/get", {"taskId": r["taskId"]})
            if t["status"] != "working":
                r = t.get("result") or {"isError": True, "content": [{"text": str(t)}]}
                break
            time.sleep(0.02)
        return r["isError"], r["content"][0]["text"], r.get("structuredContent") or {}

    def sh(self, command, **args):
        err, text, d = self.tool("coal_run", command=command, **args)
        return text if err else d["stdout"]["text"].strip()

    def diff(self, **args):
        err, text, d = self.tool("coal_context_diff", name="proj", **args)
        return text if err else {c["path"]: c["status"] for c in d["changes"]}


def put(root, rel, data, mode=0o644):
    p = os.path.join(root, rel)
    with open(p, "wb") as f:
        f.write(data)
    os.chmod(p, mode)


def failed_forks(c, m, tmp):
    """A copy of the memory for which there is no room, and a QEMU that cannot be started."""
    bad = os.path.join(tmp, "bin")
    os.mkdir(bad)
    put(bad, "cp", b"#!/bin/sh\nfor to; do :; done\necho half > \"$to\"\necho \"cp: $to: No space left on device\" >&2\nexit 1\n", 0o755)
    files = sorted(os.listdir(m.workdir))
    path = os.environ["PATH"]
    os.environ["PATH"] = bad + os.pathsep + path
    err, text, _ = c.tool("coal_fork", n=1)
    os.environ["PATH"] = path
    check("a fork without room for the memory fails", err and "No space left" in text, text)
    up = check("the VM runs on after it", c.sh("echo on", timeout_ms=5000) == "on")
    if not up:
        m._monitor("cont")
    left = [f for f in os.listdir(m.workdir) if f not in files and not f.startswith("layer-")]
    check("nothing is left of it", not left, left)
    qemu, m.qemu_cmd[0] = m.qemu_cmd[0], "/no/such/qemu"
    err, text, _ = c.tool("coal_fork", n=1, pause_parent=True)
    m.qemu_cmd[0] = qemu
    check("a fork whose copy cannot be started fails", err and "/no/such/qemu" in text, text)
    up = check("the paused VM runs on after it", c.sh("echo on", timeout_ms=5000) == "on")
    if not up:
        m._monitor("cont")


def commit_paused_copy(c):
    a = c.tool("coal_fork", n=1)[2]["children"][0]
    c.tool("coal_fork", n=2, pause_parent=True, workspace_id=a)
    err, text, _ = c.tool("coal_branch_commit", child=a)
    check("a copy that its own fork paused is committed", not err, text)
    check("and runs", c.sh("echo on", timeout_ms=5000) == "on")


def abort_during_inner_fork(c, m):
    """The outer branch is aborted while a fork inside one of its copies is loading."""
    a = c.tool("coal_fork", n=1)[2]["children"][0]
    inner, spawn, spawned = [], vmfork.spawn_child, threading.Event()

    def spawn_child(*args, **kw):
        inner.append(spawn(*args, **kw))
        spawned.set()
        return inner[-1]
    vmfork.spawn_child = spawn_child
    pids = []
    try:
        t = threading.Thread(target=lambda: c.tool("coal_fork", n=1, workspace_id=a))
        t.start()
        if spawned.wait(60):
            pids = [x.proc for x in inner if x.proc]
        err, text, _ = c.tool("coal_branch_abort")
        t.join()
    finally:
        vmfork.spawn_child = spawn
    check("an abort while a copy is being copied leaves no QEMU", not err and pids and all(p.poll() is not None for p in pids), (text, len(pids)))
    for p in pids:
        p.kill()


def restored(c, a_job, parent_job, proj):
    """What a handle and a mount from before a commit or a restore mean after it."""
    check("the kept copy's own job is found after the commit", c.tool("coal_job_status", job_id=a_job)[2].get("state") == "running")
    check("a job of the discarded VM is not", c.tool("coal_job_status", job_id=parent_job)[0])
    c.tool("coal_snapshot", name="jobs")
    late = c.tool("coal_spawn", command="sleep 100000")[2]["job_id"]
    c.tool("coal_restore", name="jobs")
    check("a job from before the snapshot is found after coal_restore", c.tool("coal_job_status", job_id=a_job)[2].get("state") == "running")
    new = c.tool("coal_spawn", command="sleep 100000")[2]["job_id"]
    err, text, _ = c.tool("coal_job_status", job_id=late)
    check("one from after it is refused, although a new job has its number", err and new.split("-")[1] == late.split("-")[1], (new, late, text))
    said = c.tool("coal_context_diff", name="proj")[1] + c.tool("coal_context_mount", path=proj, name="proj")[1]
    check("a mount from before the restore says to mount under another name", said.count("another name") == 2, said)
    err, text, _ = c.tool("coal_context_mount", path=proj, name="again")
    check("which works", not err and c.sh("cat /ctx/again/lazy.txt", timeout_ms=10000) == "lazy", text)


def forks_under_upload(c, m):
    """Forks while another thread uploads without a pause: a copy must not begin with half a frame in agentd."""
    data, stop = base64.b64encode(os.urandom(6 << 20)).decode(), threading.Event()
    failed = []

    def upload():
        while not stop.is_set():
            err, text, _ = c.tool("coal_write_file", path="/tmp/up", content_base64=data)
            if err:
                failed.append(text)
    t = threading.Thread(target=upload)
    t.start()
    time.sleep(0.5)
    for _ in range(20):
        err, text, d = c.tool("coal_fork", n=1)
        if err:
            failed.append(text)
            break
        c.tool("coal_branch_abort")
    stop.set()
    t.join()
    check("twenty forks during uploads", not failed, failed)


def run(c, m, proj, tmp):
    err, text, _ = c.tool("coal_boot", forkable=True, memory_mb=256, timeout_s=120)
    if not check("boot as a task", not err, text):
        return
    time.sleep(1)
    if not check("the VM outlives the task that booted it", m.running(), m.qemu_fate()):
        return
    c.tool("coal_reboot")                                          # so that the handles are not those of the first start
    failed_forks(c, m, tmp)
    forks_under_upload(c, m)

    err, text, d = c.tool("coal_spawn", command="echo up; sleep 100000")
    job = d.get("job_id")
    err, text, _ = c.tool("coal_context_mount", path=proj, name="proj")
    check("a host directory is mounted", not err, text)
    m.ctx.hold = threading.Event()                                 # the parent's host does not answer for now
    held = c.tool("coal_spawn", command="sha256sum < /ctx/proj/held.bin")[2]["job_id"]
    time.sleep(0.5)

    err, text, d = c.tool("coal_fork", n=2)
    if not check("fork as a task", not err and len(d.get("children", [])) == 2, text):
        return
    a, b = d["children"]
    want = hashlib.sha256(open(os.path.join(proj, "held.bin"), "rb").read()).hexdigest()
    for name, ws in (("first", a), ("second", b)):
        err, text, d = c.tool("coal_job_status", job_id=job, workspace_id=ws)
        check("the job's handle holds in the %s copy" % name, d.get("state") == "running", text)
        c.tool("coal_job_status", job_id=held, workspace_id=ws, wait_ms=15000)
        text = c.tool("coal_job_output", job_id=held, workspace_id=ws)[2].get("text", "")
        check("a file that was on its way arrives in the %s copy" % name, text.startswith(want), text)
    m.ctx.hold.set()
    m.ctx.hold = None
    c.tool("coal_job_status", job_id=held, wait_ms=15000)
    check("and in the parent", c.tool("coal_job_output", job_id=held)[2].get("text", "").startswith(want))

    a_job, parent_job = [c.tool("coal_spawn", command="sleep 100000", **ws)[2]["job_id"] for ws in ({"workspace_id": a}, {})]
    err, text, _ = c.tool("coal_job_signal", job_id=a_job, signal=9)
    check("the parent refuses the handle of a job in a copy", err and "another copy" in text, text)
    check("and its own job with that number runs on", c.tool("coal_job_status", job_id=parent_job)[2].get("state") == "running", (a_job, parent_job))

    check("a copy fetches a file nobody has opened", c.sh("cat /ctx/proj/lazy.txt", workspace_id=a, timeout_ms=10000) == "lazy")
    c.sh("echo changed > /ctx/proj/a.txt", workspace_id=a)
    c.tool("coal_write_file", path="/ctx/proj/run.sh", content="#!/bin/sh\necho two\n", workspace_id=a)
    check("a script stays executable when it is replaced", c.sh("/ctx/proj/run.sh", workspace_id=a) == "two")
    changed = {"a.txt": "modified", "run.sh": "modified"}
    check("the copy's diff has its changes", c.diff(workspace_id=a) == changed, c.diff(workspace_id=a))
    check("the other copy and the parent have none", c.diff(workspace_id=b) == {} and c.diff() == {}, (c.diff(workspace_id=b), c.diff()))

    err, text, d = c.tool("coal_fork", n=1, workspace_id=a)
    grand = (d.get("children") or ["none"])[0]
    check("a copy of a copy answers to its workspace_id", c.sh("cat /ctx/proj/a.txt", workspace_id=grand) == "changed", text)
    c.sh("echo b >> /ctx/proj/b.txt", workspace_id=grand)
    changed["b.txt"] = "modified"
    check("its diff has the changes of both", c.diff(workspace_id=grand) == changed, c.diff(workspace_id=grand))
    err, text, _ = c.tool("coal_branch_commit", child=grand, workspace_id=a)
    check("it is committed into its parent", not err, text)
    err, text, _ = c.tool("coal_branch_commit", child=a)
    check("which becomes the VM", not err and m.branch is None, text)

    check("the job runs on in it", c.tool("coal_job_status", job_id=job)[2].get("state") == "running")
    check("it still fetches from the host", c.sh("cat /ctx/proj/late.txt", timeout_ms=10000) == "late")
    err, text, d = c.tool("coal_context_diff", name="proj")
    check("its diff is that of the kept copies", {x["path"]: x["status"] for x in d.get("changes", [])} == changed, text)
    err, text, _ = c.tool("coal_context_apply", name="proj", expected_diff_sha256=d.get("diff_sha256", "none"))
    host = {rel: open(os.path.join(proj, rel)).read() for rel in changed}
    check("the reviewed diff is applied to the host", not err and host == {"a.txt": "changed\n", "b.txt": "b0\nb\n", "run.sh": "#!/bin/sh\necho two\n"}, (text, host))
    check("nothing is left to apply", c.diff() == {}, c.diff())
    restored(c, a_job, parent_job, proj)
    commit_paused_copy(c)
    abort_during_inner_fork(c, m)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    a = ap.parse_args()
    os.environ["COAL_BUILD_DIR"] = a.build_dir
    tmp = tempfile.mkdtemp(prefix="mcp-vmfork-")
    proj = os.path.join(tmp, "proj")
    os.mkdir(proj)
    for rel, data, mode in (("a.txt", b"a\n", 0o644), ("b.txt", b"b0\n", 0o644), ("lazy.txt", b"lazy\n", 0o644), ("late.txt", b"late\n", 0o644),
                            ("held.bin", bytes(range(256)) * 800, 0o644), ("run.sh", b"#!/bin/sh\necho one\n", 0o755)):
        put(proj, rel, data, mode)
    os.environ["COAL_CONTEXT_ROOTS"], os.environ["COAL_CONTEXT_CAS"] = tmp, os.path.join(tmp, "ctx")
    m = Machine()
    try:
        run(Client(m, os.path.join(tmp, "runs")), m, proj, tmp)
    finally:
        m.shutdown()
        shutil.rmtree(tmp, ignore_errors=True)
    print("mcp_vmfork_test: %s (%d failed)" % ("FAILED" if failures else "PASSED", len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
