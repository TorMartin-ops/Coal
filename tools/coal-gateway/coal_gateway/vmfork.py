"""Whole-VM snapshot, restore and fork on QEMU.

A VM booted `forkable` keeps its RAM in a file on tmpfs (memory-backend-file, share=on) and its disk as a qcow2
overlay of the image. Freezing it means: pause, write the CPU and device state with QEMU's migration (RAM left out,
x-ignore-shared: the RAM file is the memory), and switch the disk to a new overlay so the old one becomes a read-only
layer. A child is a new QEMU that loads that state, maps the parent's RAM file MAP_PRIVATE (so host pages are shared
copy-on-write; QEMU 8.2 has no mapped-ram, a small LD_PRELOAD shim turns the backend's MAP_SHARED into MAP_PRIVATE)
and runs on its own overlay of the frozen disk layer. The parent stays paused while children exist: they read its RAM
file. After the child runs, the guest is told it was cloned (/dev/vmgen: generation and wall clock, /dev/urandom:
fresh entropy), through agentd.

A child's RAM is private, not in a file, so freezing a child (or a restored VM) sends its RAM through the migration
stream instead; the VM it starts then owns a copy of it.
"""
import base64
import json
import os
import re
import shutil
import socket
import subprocess
import tempfile
import time

from .agent import AgentClient
from .errors import ToolError
from .transport import parse_address

SHIM_SOURCE = r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <limits.h>
#include <stdio.h>

/* COAL_PRIVATE_MAP=PATH: mappings of that file become MAP_PRIVATE (copy-on-write) instead of MAP_SHARED. */
static void *(*real_mmap)(void *, size_t, int, int, int, off_t);

static int is_target(int fd) {
    const char *want = getenv("COAL_PRIVATE_MAP");
    char link[64], path[PATH_MAX];
    ssize_t n;

    if (!want || fd < 0) return 0;
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    n = readlink(link, path, sizeof path - 1);
    if (n < 0) return 0;
    path[n] = 0;
    return strcmp(path, want) == 0;
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    if (!real_mmap) real_mmap = dlsym(RTLD_NEXT, "mmap");
    if ((flags & MAP_SHARED) && is_target(fd)) flags = (flags & ~(MAP_SHARED | 0x3)) | MAP_PRIVATE;
    return real_mmap(addr, len, prot, flags, fd, off);
}

void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off_t off) { return mmap(addr, len, prot, flags, fd, off); }
"""


def fork_root():
    """Where RAM files live: tmpfs, so they are memory and not disk."""
    for d in ("/dev/shm", tempfile.gettempdir()):
        if os.path.isdir(d) and os.access(d, os.W_OK):
            return d
    return None


def shim_path():
    """The compiled LD_PRELOAD shim (built once per user, next to the other gateway state)."""
    d = os.path.join(os.environ.get("XDG_CACHE_HOME", os.path.expanduser("~/.cache")), "coal-gateway")
    so = os.path.join(d, "private_map.so")
    src = os.path.join(d, "private_map.c")
    if os.path.exists(so):
        return so
    os.makedirs(d, mode=0o700, exist_ok=True)
    with open(src, "w") as f:
        f.write(SHIM_SOURCE)
    cc = shutil.which("gcc") or shutil.which("cc")
    if cc is None:
        raise ToolError("fork needs a C compiler once (gcc) to build its QEMU shim")
    tmp = so + ".%d" % os.getpid()
    p = subprocess.run([cc, "-shared", "-fPIC", "-O2", "-o", tmp, src, "-ldl"], capture_output=True, text=True)
    if p.returncode:
        raise ToolError("cannot build the fork shim: %s" % p.stderr.strip()[-300:])
    os.replace(tmp, so)
    return so


def _img(args):
    p = subprocess.run(["qemu-img"] + args, capture_output=True, text=True)
    if p.returncode:
        raise ToolError("qemu-img %s: %s" % (args[0], (p.stderr or p.stdout).strip()[-300:]))


def make_overlay(base, top, base_format="raw"):
    """A qcow2 file `top` that reads through to `base`; returns its path."""
    _img(["create", "-q", "-f", "qcow2", "-b", base, "-F", base_format, top])
    return top


def parent_args(workdir, mem_mb):
    """QEMU arguments that make a VM freezable: RAM in a file, and a QMP socket."""
    return ["-object", "memory-backend-file,id=ram0,size=%dM,mem-path=%s,share=on" % (mem_mb, os.path.join(workdir, "ram")),
            "-machine", "pc,memory-backend=ram0", "-qmp", "unix:%s,server=on,wait=off" % os.path.join(workdir, "qmp.sock")]


class Qmp:
    """A short-lived QMP connection."""

    def __init__(self, path, timeout=30.0):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(timeout)
        self.buf = b""
        try:
            self.s.connect(path)
        except OSError as e:
            raise ToolError("QEMU's QMP socket: %s" % e)
        self._read()                                   # greeting
        self.cmd("qmp_capabilities")

    def _read(self):
        while True:
            while b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                if line.strip():
                    msg = json.loads(line)
                    if "event" not in msg:
                        return msg
            try:
                d = self.s.recv(65536)
            except socket.timeout:
                raise ToolError("QEMU did not answer on QMP")
            if not d:
                raise ToolError("QEMU closed its QMP socket")
            self.buf += d

    def cmd(self, name, **args):
        self.s.sendall(json.dumps({"execute": name, "arguments": args} if args else {"execute": name}).encode() + b"\n")
        msg = self._read()
        if "error" in msg:
            raise ToolError("QMP %s: %s" % (name, msg["error"].get("desc", msg["error"])))
        return msg.get("return")

    def close(self):
        self.s.close()


def _wait_migration(q, want, timeout=120.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        info = q.cmd("query-migrate")
        st = info.get("status")
        if st == want:
            return info
        if st in ("failed", "cancelled"):
            raise ToolError("migration %s: %s" % (st, info.get("error-desc", "")))
        time.sleep(0.01)
    raise ToolError("migration did not reach %r within %.0fs" % (want, timeout))


class Frozen:
    """What a freeze leaves: the device state file, where the memory is, and the read-only disk layer."""

    def __init__(self, state, ram, disk, ram_in_file, mem_mb, workdir):
        self.state, self.ram, self.disk, self.ram_in_file = state, ram, disk, ram_in_file
        self.mem_mb, self.workdir = mem_mb, workdir


def freeze(machine, tag):
    """Pauses the machine and writes its state next to its work directory. The machine stays paused."""
    if not getattr(machine, "forkable", False):
        raise ToolError("this VM was not booted forkable; coal_boot with forkable=true (or COAL_FORKABLE=1) first")
    if not machine.running():
        raise ToolError("Coal is not running; call coal_boot")
    wd = machine.workdir
    q = Qmp(os.path.join(wd, "qmp.sock"))
    try:
        machine.need_agent().request("exec", timeout=40, cmd="sync", timeout_ms=30000)   # guest buffers into the disk
        q.cmd("stop")
        state = os.path.join(wd, "state-%s" % tag)
        top = os.path.join(wd, "layer-%s.qcow2" % tag)
        in_file = not getattr(machine, "ram_private", False)
        q.cmd("migrate-set-capabilities", capabilities=[{"capability": "x-ignore-shared", "state": in_file}])
        q.cmd("blockdev-snapshot-sync", device="root", **{"snapshot-file": top, "format": "qcow2"})
        # the frozen layer is the file the disk was on until now; the new overlay is `top`
        frozen_disk = machine.disk_file
        machine.disk_file = top
        q.cmd("migrate", uri="exec:cat > %s" % state)
        _wait_migration(q, "completed")
    except ToolError:
        try:
            q.cmd("cont")
        except ToolError:
            pass
        raise
    finally:
        q.close()
    return Frozen(state, os.path.join(wd, "ram") if in_file else None, frozen_disk, in_file, machine.memory_mb, wd)


def resume(machine):
    q = Qmp(os.path.join(machine.workdir, "qmp.sock"))
    try:
        q.cmd("cont")
    finally:
        q.close()


def child_command(machine, workdir, frozen_disk, ram_file, private):
    """The parent's QEMU command line with this child's own paths, started paused and waiting for its state."""
    old = machine.workdir
    cmd = []
    for a in machine.qemu_cmd:
        a = a.replace(old, workdir)
        cmd.append(a)
    out = []
    for a in cmd:
        a = re.sub(r"^file=[^,]+(,if=none,id=root)", lambda m: "file=%s%s" % (os.path.join(workdir, "disk.qcow2"), m.group(1)), a)
        a = re.sub(r"mem-path=[^,]+", "mem-path=%s" % ram_file, a)
        out.append(a)
    return out + ["-S", "-incoming", "defer"]


def start_child(machine, frozen, index, kind="fork"):
    """Starts one VM from `frozen` and returns a Child. The caller owns it from here."""
    return load_child(frozen, spawn_child(machine, frozen, index, kind))


def spawn_child(machine, frozen, index, kind="fork"):
    """Starts the child's QEMU, paused and waiting for its state. Call it from the thread that lives as long as the
    gateway: QEMU dies with the thread that started it (PR_SET_PDEATHSIG is per thread)."""
    from .machine import Machine, _die_with_parent, _drain
    import collections
    import threading
    t0 = time.monotonic()
    wd = tempfile.mkdtemp(prefix="coal-%s%d-" % (kind, index), dir=fork_root())
    os.chmod(wd, 0o700)
    disk = os.path.join(wd, "disk.qcow2")
    make_overlay(frozen.disk, disk, base_format="qcow2" if frozen.disk.endswith(".qcow2") else "raw")
    # the memory: the frozen RAM file mapped privately; or, when the parent's RAM is not in a file, an empty file that
    # the migration stream fills
    ram = frozen.ram or os.path.join(wd, "ram")
    qemu_cmd = child_command(machine, wd, frozen.disk, ram, frozen.ram_in_file)
    env = dict(os.environ)
    if frozen.ram_in_file:
        env.update(LD_PRELOAD=shim_path(), COAL_PRIVATE_MAP=ram)
    child = Machine(attach=None, virtio="")
    child.virtio = machine.virtio
    child.build_dir, child.workdir, child.forkable = machine.build_dir, wd, True
    child.memory_mb, child.disk_file, child.qemu_cmd = machine.memory_mb, disk, qemu_cmd[:-3]
    child.ram_private = frozen.ram_in_file
    child.ws_override = "%s-%s%d" % (machine.workspace_id, kind[0], index)
    child.proc = subprocess.Popen(qemu_cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                                  preexec_fn=_die_with_parent, start_new_session=True, env=env)
    child.qemu_stderr = collections.deque(maxlen=20)
    child.stderr_thread = threading.Thread(target=_drain, args=(child.proc.stderr, child.qemu_stderr), daemon=True)
    child.stderr_thread.start()
    child.slot = None                                          # the family runs under the parent's slot
    child.fork_t0 = t0
    return child


def load_child(frozen, child):
    """Feeds the frozen state to a spawned child, resumes it and connects to its agentd."""
    wd = child.workdir
    t0 = child.fork_t0
    com2 = os.path.join(wd, "com2.sock")
    deadline = time.monotonic() + 30
    while not (os.path.exists(os.path.join(wd, "qmp.sock")) and os.path.exists(com2)) and time.monotonic() < deadline:
        if child.proc.poll() is not None:
            raise ToolError("the child QEMU exited at start: %s" % child.qemu_fate())
        time.sleep(0.005)
    q = Qmp(os.path.join(wd, "qmp.sock"))
    try:
        q.cmd("migrate-set-capabilities", capabilities=[{"capability": "x-ignore-shared", "state": frozen.ram_in_file}])
        q.cmd("migrate-incoming", uri="exec:cat %s" % frozen.state)
        _wait_migration_incoming(q)
        t_loaded = time.monotonic()
        q.cmd("cont")
    finally:
        q.close()
    child.agent = AgentClient(parse_address("unix:" + com2))
    child.agent.explain = child.qemu_fate
    child.fork_timing = {"load_s": t_loaded - t0}
    return child


def _wait_migration_incoming(q, timeout=60.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if q.cmd("query-status").get("status") != "inmigrate":
            return
        time.sleep(0.003)
    raise ToolError("the child did not finish loading its state")


def notify_cloned(child, generation):
    """Tells the guest it is a clone: new entropy, the generation, and the host's time."""
    now = time.time()
    secs = int(now)
    ns = int((now - secs) * 1e9)
    a = child.agent
    entropy = os.urandom(32)
    a.request("fs.write", path="/dev/urandom", data=base64.b64encode(entropy).decode(), append=True)
    text = ("%d %d %d" % (generation, secs, ns)).encode()
    a.request("fs.write", path="/dev/vmgen", data=base64.b64encode(text).decode(), append=True)


def pss_kb(pid):
    """Proportional set size and resident size of a process in kB, from smaps_rollup."""
    out = {"pss": 0, "rss": 0}
    try:
        with open("/proc/%d/smaps_rollup" % pid) as f:
            for line in f:
                k, _, v = line.partition(":")
                if k in ("Pss", "Rss"):
                    out[k.lower()] = int(v.split()[0])
    except OSError:
        pass
    return out


class Branch:
    """Children of one paused parent. Open until committed or aborted."""

    def __init__(self, frozen, children, timing):
        self.frozen, self.children, self.timing = frozen, children, timing


def _kill(m):
    if m.agent:
        m.agent.close()
    if m.proc is not None and m.proc.poll() is None:
        m.proc.kill()
        m.proc.wait()
    if m.workdir:
        shutil.rmtree(m.workdir, ignore_errors=True)
    m.proc, m.workdir = None, None


def fork(machine, n):
    """Pauses `machine`, starts n children from its state and tells each guest it is a clone. Returns timing data."""
    if machine.branch is not None:
        raise ToolError("a branch is open (%d children); coal_branch_commit or coal_branch_abort first" % len(machine.branch.children))
    if not 1 <= n <= 64:
        raise ToolError("n must be 1..64")
    t0 = time.monotonic()
    frozen = freeze(machine, "b%d" % int(time.time()))
    t_frozen = time.monotonic()
    generation = machine.generation + 1
    kids, errors, times = [None] * n, [], [None] * n
    import threading

    def one(i):
        try:
            t1 = starts[i]
            c = load_child(frozen, spawned[i])
            if not c.agent.wait_ready(60, c.running):
                raise ToolError("child %d: agentd did not answer: %s" % (i + 1, c.qemu_fate()))
            notify_cloned(c, generation)
            c.generation = generation
            kids[i] = c
            times[i] = time.monotonic() - t1
        except ToolError as e:
            errors.append(str(e))
        except BaseException as e:           # noqa: BLE001 - one child's failure must not leak the others
            import traceback
            errors.append(repr(e) + " " + traceback.format_exc().strip().splitlines()[-3].strip())

    spawned, starts = [], []
    for i in range(n):
        starts.append(time.monotonic())
        try:
            spawned.append(spawn_child(machine, frozen, i + 1))
        except BaseException:
            for c in spawned:
                _kill(c)
            raise
    threads = [threading.Thread(target=one, args=(i,)) for i in range(n)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    if errors:
        for c in spawned:
            _kill(c)
        try:
            resume(machine)
        except ToolError:
            pass
        raise ToolError("fork failed: " + "; ".join(errors[:3]))
    machine.branch = Branch(frozen, kids, {"freeze_s": t_frozen - t0, "child_ready_s": times, "total_s": time.monotonic() - t0})
    machine.children = {c.workspace_id: c for c in kids}
    return machine.branch.timing


def abort(machine):
    b = machine.branch
    if b is None:
        raise ToolError("no branch is open")
    for c in b.children:
        _kill(c)
    machine.branch, machine.children = None, {}
    resume(machine)
    try:
        notify_cloned(machine, machine.generation)       # the parent's clock stood still while it was paused
    except ToolError:
        pass


def commit(machine, workspace_id):
    b = machine.branch
    if b is None:
        raise ToolError("no branch is open")
    keep = machine.children.get(workspace_id)
    if keep is None:
        raise ToolError("unknown workspace_id %r; children: %s" % (workspace_id, ", ".join(machine.children)))
    for c in b.children:
        if c is not keep:
            _kill(c)
    old_agent, old_proc, old_wd = machine.agent, machine.proc, machine.workdir
    if old_agent:
        old_agent.close()
    if old_proc is not None and old_proc.poll() is None:
        old_proc.kill()
        old_proc.wait()
    if old_wd:
        machine.keep_dirs.append(old_wd)               # the child's disk layers and RAM file chain back to it
    for attr in ("proc", "agent", "workdir", "qemu_cmd", "disk_file", "ram_private", "qemu_stderr", "stderr_thread", "generation"):
        setattr(machine, attr, getattr(keep, attr))
    machine.keep_dirs += keep.keep_dirs
    machine.agent.explain = machine.qemu_fate
    machine.branch, machine.children = None, {}


def _copy_sparse(src, dst):
    subprocess.run(["cp", "--sparse=always", src, dst], check=True)


def save(machine, name, dest):
    """A snapshot that survives the VM: state, memory and a flattened disk in `dest`. The VM goes on afterwards."""
    if machine.branch is not None:
        raise ToolError("a branch is open; commit or abort it first")
    t0 = time.monotonic()
    frozen = freeze(machine, "snap")
    try:
        os.makedirs(dest, mode=0o700, exist_ok=True)
        shutil.copyfile(frozen.state, os.path.join(dest, "state"))
        if frozen.ram:
            _copy_sparse(frozen.ram, os.path.join(dest, "ram"))
        _img(["convert", "-q", "-O", "qcow2", frozen.disk, os.path.join(dest, "disk.qcow2")])
        meta = {"name": name, "memory_mb": machine.memory_mb, "ram_in_file": bool(frozen.ram), "cmd": machine.qemu_cmd,
                "workdir": machine.workdir, "generation": machine.generation, "created": time.time(),
                "kernel_bytes": os.path.getsize(os.path.join(machine.build_dir, "kernel.bin"))}
        with open(os.path.join(dest, "meta.json"), "w") as f:
            json.dump(meta, f)
    finally:
        resume(machine)
    try:
        notify_cloned(machine, machine.generation)
    except ToolError:
        pass
    return time.monotonic() - t0


def load(machine, src):
    """Replaces the running VM (if any) by the one in snapshot directory `src`. Returns seconds to agentd-ready."""
    from .machine import Machine
    with open(os.path.join(src, "meta.json")) as f:
        meta = json.load(f)
    k = os.path.join(machine.build_dir, "kernel.bin")
    if os.path.exists(k) and os.path.getsize(k) != meta["kernel_bytes"]:
        raise ToolError("the kernel changed since this snapshot was taken; it cannot be restored")
    t0 = time.monotonic()
    shell = Machine(attach=None, virtio="")
    shell.virtio, shell.workdir, shell.qemu_cmd, shell.memory_mb = machine.virtio, meta["workdir"], meta["cmd"], meta["memory_mb"]
    shell.build_dir = machine.build_dir
    frozen = Frozen(os.path.join(src, "state"), os.path.join(src, "ram") if meta["ram_in_file"] else None,
                    os.path.join(src, "disk.qcow2"), meta["ram_in_file"], meta["memory_mb"], src)
    c = start_child(shell, frozen, 0, kind="restore")
    if not c.agent.wait_ready(60, c.running):
        _kill(c)
        raise ToolError("the restored VM did not answer: %s" % c.qemu_fate())
    gen = meta["generation"] + 1
    notify_cloned(c, gen)
    c.generation = gen
    if machine.agent:
        machine.agent.close()
    if machine.proc is not None and machine.proc.poll() is None:
        machine.proc.kill()
        machine.proc.wait()
    if machine.workdir:
        shutil.rmtree(machine.workdir, ignore_errors=True)
    for attr in ("proc", "agent", "workdir", "qemu_cmd", "disk_file", "ram_private", "qemu_stderr", "stderr_thread", "generation"):
        setattr(machine, attr, getattr(c, attr))
    machine.forkable = True
    machine.memory_mb = meta["memory_mb"]
    machine.agent.explain = machine.qemu_fate
    return time.monotonic() - t0
