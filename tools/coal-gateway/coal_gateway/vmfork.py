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
import shlex
import shutil
import socket
import struct
import subprocess
import tempfile
import time

from .agent import AgentClient, scaled
from .errors import ToolError
from .transport import parse_address

SHIM_SOURCE = r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <malloc.h>
#include <pthread.h>

/* COAL_PRIVATE_MAP=PATH: mappings of that file become MAP_PRIVATE (copy-on-write) instead of MAP_SHARED.
   A write to a private page that is a hole in the file would first make the page in the file and then copy it, so memory that no
   other VM ever wrote would cost twice, once of it for good. The holes are therefore plain empty memory, those of HOLE_MIN and more:
   nobody writes the file while it is mapped like this, so a hole stays one. */
enum { HOLE_MIN = 256 << 10, HOLE_COUNT = 4096 };              /* a mapping each; the kernel allows a process 65,530 */
static void *(*real_mmap)(void *, size_t, int, int, int, off_t);
static char *ram, *ram_end;

static int is_target(int fd) {
    const char *want = getenv("COAL_PRIVATE_MAP");
    struct stat a, b;

    return want && fd >= 0 && stat(want, &a) == 0 && fstat(fd, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

static int empty_holes(char *at, size_t len, int prot, int fd, off_t off) {
    off_t end = off + (off_t)len, hole = off, data;
    int n;

    for (n = 0; n < HOLE_COUNT && hole < end; n++) {
        hole = lseek(fd, hole, SEEK_HOLE);
        if (hole < 0 || hole >= end) break;                    /* no holes, or a file system that does not know them */
        data = lseek(fd, hole, SEEK_DATA);
        if (data < 0 || data > end) data = end;
        if (data - hole >= HOLE_MIN &&
            real_mmap(at + (hole - off), (size_t)(data - hole), prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
            return -1;
        hole = data;
    }
    return 0;
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    char *p;
    off_t pos;

    if (!real_mmap) real_mmap = dlsym(RTLD_NEXT, "mmap");
    if (!(flags & MAP_SHARED) || !is_target(fd)) return real_mmap(addr, len, prot, flags, fd, off);
    p = real_mmap(addr, len, prot, (flags & ~MAP_SHARED_VALIDATE) | MAP_PRIVATE, fd, off);
    if (p == MAP_FAILED) return p;
    pos = lseek(fd, 0, SEEK_CUR);
    if (empty_holes(p, len, prot, fd, off) < 0) {
        munmap(p, len);
        return MAP_FAILED;
    }
    lseek(fd, pos, SEEK_SET);
    ram = p;
    ram_end = p + len;
    return p;
}

/* QEMU asks for huge pages for guest RAM. A file on tmpfs does not give them; the empty parts would, 2 MiB for every page touched. */
int madvise(void *addr, size_t len, int advice) {
    static int (*real)(void *, size_t, int);
    if (advice == MADV_HUGEPAGE && (char *)addr >= ram && (char *)addr < ram_end) return 0;
    if (!real) real = dlsym(RTLD_NEXT, "madvise");
    return real(addr, len, advice);
}

/* A guest that reports free pages makes QEMU punch holes into the RAM file and then drop its own mapping of them. In a private
   mapping of a file that others read only the second may happen: it drops this VM's copies, and the file stays as it is. */
int fallocate64(int fd, int mode, off64_t off, off64_t len) {
    static int (*real)(int, int, off64_t, off64_t);
    if (is_target(fd)) {
        if (mode & FALLOC_FL_PUNCH_HOLE) return 0;
        errno = EPERM;
        return -1;
    }
    if (!real) real = dlsym(RTLD_NEXT, "fallocate64");
    return real(fd, mode, off, len);
}

int fallocate(int fd, int mode, off_t off, off_t len) { return fallocate64(fd, mode, off, len); }

/* COAL_TRIM_MS=N: once, N ms from now, give the free pages of the heap back to the host. Starting up leaves about 3 MiB of
   them; the full QEMU trims its heap by itself when it is idle, the microvm build does not. */
static void *trim(void *ms) {
    usleep((useconds_t)(long)ms * 1000);
    malloc_trim(0);
    return NULL;
}

__attribute__((constructor)) static void start(void) {
    const char *ms = getenv("COAL_TRIM_MS");
    pthread_attr_t a;
    pthread_t t;

    if (!ms) return;
    long n = atol(ms);
    unsetenv("COAL_TRIM_MS");                   /* not for the programs QEMU starts */
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 65536);
    pthread_create(&t, &a, trim, (void *)n);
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
    so = os.path.join(d, "qemu_shim_5.so")                       # a new number when SHIM_SOURCE changes
    src = os.path.join(d, "qemu_shim_5.c")
    if os.path.exists(so):
        return so
    ready = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "shim", os.path.basename(so))
    if os.path.exists(ready):                                    # a release brings it along: no compiler needed
        return ready
    os.makedirs(d, mode=0o700, exist_ok=True)
    with open(src, "w") as f:
        f.write(SHIM_SOURCE)
    cc = shutil.which("gcc") or shutil.which("cc")
    if cc is None:
        raise ToolError("fork needs a C compiler once (gcc) to build its QEMU shim")
    tmp = so + ".%d" % os.getpid()
    p = subprocess.run([cc, "-shared", "-fPIC", "-O2", "-o", tmp, src, "-ldl", "-lpthread"], capture_output=True, text=True)
    if p.returncode:
        raise ToolError("cannot build the fork shim: %s" % p.stderr.strip()[-300:])
    os.replace(tmp, so)
    return so


TRIM_MS = 2000


def shim_env(qemu, private_map=None):
    """The environment for QEMU program `qemu`: with the shim when the RAM file `private_map` is to be mapped privately, or when the
    program is one that keeps the heap its start left free. None is the unchanged environment."""
    trims = os.path.basename(qemu) == "qemu-system-x86_64-microvm"
    if not (private_map or trims):
        return None
    try:
        env = dict(os.environ, LD_PRELOAD=shim_path())
    except (ToolError, OSError):
        if private_map:
            raise
        return None                                              # no compiler: 3 MiB more, nothing else
    if private_map:
        env["COAL_PRIVATE_MAP"] = private_map
    if trims:
        env["COAL_TRIM_MS"] = str(TRIM_MS)
    return env


OWNER = "owner"


def _starttime(pid):
    """Start time of a process in clock ticks since boot (field 22 of /proc/PID/stat); None when it does not exist."""
    try:
        with open("/proc/%d/stat" % pid) as f:
            return f.read().rsplit(")", 1)[1].split()[19]
    except (OSError, IndexError):
        return None


def stamp_owner(workdir):
    """Marks a work directory with the gateway process that made it, so a later gateway can tell it was abandoned."""
    with open(os.path.join(workdir, OWNER), "w") as f:
        f.write("%d %s\n" % (os.getpid(), _starttime(os.getpid())))


def sweep_stale(root=None):
    """Removes work directories (and QEMU processes) left behind by a gateway that crashed or was killed. A directory is
    abandoned when its owner process no longer exists; one without an owner stamp is abandoned after ten minutes. Returns
    the number removed."""
    root = root or fork_root()
    removed = 0
    if not root:
        return 0
    for name in os.listdir(root):
        d = os.path.join(root, name)
        if not name.startswith("coal-") or not os.path.isdir(d) or os.stat(d).st_uid != os.getuid():
            continue
        try:
            with open(os.path.join(d, OWNER)) as f:
                pid, start = f.read().split()
            if _starttime(int(pid)) == start:
                continue                                         # its gateway is alive
        except (OSError, ValueError):
            if time.time() - os.stat(d).st_mtime < 600:
                continue
        try:                                                     # a QEMU still running from it
            with open(os.path.join(d, "qemu.pid")) as f:
                qpid = int(f.read().split()[0])
            with open("/proc/%d/cmdline" % qpid, "rb") as f:
                if d.encode() in f.read():
                    os.kill(qpid, 9)
        except (OSError, ValueError, IndexError):
            pass
        shutil.rmtree(d, ignore_errors=True)
        removed += 1
    return removed


def idle_limit_s():
    try:
        return float(os.environ.get("COAL_FORK_IDLE_S", "1800"))
    except ValueError:
        return 1800.0


def _img(args):
    p = subprocess.run(["qemu-img"] + args, capture_output=True, text=True)
    if p.returncode:
        raise ToolError("qemu-img %s: %s" % (args[0], (p.stderr or p.stdout).strip()[-300:]))


def make_overlay(base, top, base_format="raw"):
    """A qcow2 file `top` that reads through to `base`; returns its path."""
    _img(["create", "-q", "-f", "qcow2", "-b", base, "-F", base_format, top])
    return top


def parent_args(workdir, mem_mb, machine="pc"):
    """QEMU arguments that make a VM freezable: RAM in a file, and a QMP socket."""
    return ["-object", "memory-backend-file,id=ram0,size=%dM,mem-path=%s,share=on" % (mem_mb, os.path.join(workdir, "ram")),
            "-machine", machine + ",memory-backend=ram0", "-qmp", "unix:%s,server=on,wait=off" % os.path.join(workdir, "qmp.sock")]


class Qmp:
    """A short-lived QMP connection."""

    def __init__(self, path, timeout=30.0):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(timeout)
        self.buf = b""
        try:
            self.s.connect(path)
        except OSError as e:
            self.s.close()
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
        self.boot_seq = 0                         # AgentClient.boot_seq of the VM: the run log's boot number goes on
        self.lives = {}                           # AgentClient.lives() of the VM: the handles of its jobs hold in the copies as well
        self.ctx = self.mounts = None             # the VM's ContextMounts, and what its frozen() gave while the VM stood still
        self.ram_copy = False                     # the RAM file is a copy made for the children (the parent runs on)


def freeze(machine, tag, keep_running=False):
    """Pauses the machine and writes its state next to its work directory. The machine stays paused, unless keep_running:
    then its RAM file is copied (only the pages it has touched) so the children's memory no longer changes under them, and
    the machine runs on at once."""
    if not getattr(machine, "forkable", False):
        raise ToolError("this VM was not booted forkable; coal_boot with forkable=true (or COAL_FORKABLE=1) first")
    if not machine.running():
        raise ToolError("Coal is not running; call coal_boot")
    wd = machine.workdir
    agent = machine.need_agent()
    # Nothing may be on its way to agentd behind the sync: stopped with half a frame in, a copy waits for a rest that its host never
    # sends, and takes the pings for it. So other senders wait until the state is written.
    if not agent.wlock.acquire(timeout=scaled(40)):
        raise ToolError("the VM does not take what is being sent to it, so it cannot be copied now")
    q = copy = None
    state = os.path.join(wd, "state-%s" % tag)
    try:
        q = Qmp(os.path.join(wd, "qmp.sock"))
        agent.request("exec", timeout=40, cmd="sync", timeout_ms=30000)   # guest buffers into the disk
        q.cmd("stop")
        lives = agent.lives()
        ctx = machine.ctx if machine.ctx is not None and machine.ctx.client is agent else None
        mounts = ctx.frozen() if ctx else None
        top = os.path.join(wd, "layer-%s.qcow2" % tag)
        in_file = not getattr(machine, "ram_private", False)
        q.cmd("migrate-set-capabilities", capabilities=[{"capability": "x-ignore-shared", "state": in_file}])
        q.cmd("blockdev-snapshot-sync", device="root", **{"snapshot-file": top, "format": "qcow2"})
        # the frozen layer is the file the disk was on until now; the new overlay is `top`
        frozen_disk = machine.disk_file
        machine.disk_file = top
        q.cmd("migrate", uri="exec:cat > " + shlex.quote(state))
        _wait_migration(q, "completed")
        ram = os.path.join(wd, "ram")
        if keep_running and in_file:
            ram = copy = os.path.join(wd, "ram-%s" % tag)
            _copy_sparse(os.path.join(wd, "ram"), ram)
        if keep_running:
            q.cmd("cont")
    except BaseException:                         # whatever failed: the machine must not stay paused, with nobody to resume it
        _unlink(state, copy)                      # first: on a full /dev/shm the machine itself needs the room to go on
        try:
            if q:
                q.cmd("cont")
        except (ToolError, OSError):
            pass
        raise
    finally:
        agent.wlock.release()
        if q:
            q.close()
    f = Frozen(state, ram if in_file else None, frozen_disk, in_file, machine.memory_mb, wd)
    f.ram_copy = bool(keep_running and in_file)
    f.boot_seq, f.lives, f.ctx, f.mounts = agent.boot_seq, lives, ctx, mounts
    return f


def _unlink(*paths):
    for p in paths:
        try:
            if p:
                os.unlink(p)
        except OSError:
            pass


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


def check_private(pid, ram):
    """Raises ToolError unless process `pid` maps the file `ram` copy-on-write only. The shim is a request to the loader, which
    ignores it without an error when it cannot load it; the VM would then write into memory that others read."""
    want, st, shared = os.path.realpath(ram), os.stat(ram), []
    file_id = "%02x:%02x" % (os.major(st.st_dev), os.minor(st.st_dev)), str(st.st_ino)
    try:
        with open("/proc/%d/maps" % pid) as f:
            for line in f:
                w = line.rstrip("\n").split(None, 5)
                if (w[3], w[4]) == file_id or w[5:] == [want]:   # some file systems show another device or inode here than stat does
                    shared.append(w[1][3] != "p")
    except OSError as e:
        raise ToolError("cannot read how QEMU maps the VM's memory: %s" % e)
    if not shared or any(shared):
        raise ToolError("QEMU does not map %s copy-on-write, so this VM would change the memory of others; it was not started. The shim %s "
                        "did not load: set XDG_CACHE_HOME to a directory on a file system that allows programs, with no space or colon in "
                        "its path" % (ram, shim_path()))


def start_child(machine, frozen, index, kind="fork"):
    """Starts one VM from `frozen` and returns a Child. The caller owns it from here."""
    child = spawn_child(machine, frozen, index, kind)
    try:
        return load_child(frozen, child)
    except BaseException:
        _kill(child)
        raise


def spawn_child(machine, frozen, index, kind="fork"):
    """Starts the child's QEMU, paused and waiting for its state."""
    wd = tempfile.mkdtemp(prefix="coal-%s%d-" % (kind, index), dir=fork_root())
    try:
        return _spawn_in(wd, machine, frozen, index, kind)
    except BaseException:
        shutil.rmtree(wd, ignore_errors=True)
        raise


def _spawn_in(wd, machine, frozen, index, kind):
    from .machine import Machine, _drain, qemu_child_setup, qemu_env, start_process
    import collections
    import threading
    t0 = time.monotonic()
    os.chmod(wd, 0o700)
    stamp_owner(wd)
    disk = os.path.join(wd, "disk.qcow2")
    make_overlay(frozen.disk, disk, base_format="qcow2" if frozen.disk.endswith(".qcow2") else "raw")
    # the memory: the frozen RAM file mapped privately; or, when the parent's RAM is not in a file, an empty file that
    # the migration stream fills
    ram = frozen.ram or os.path.join(wd, "ram")
    qemu_cmd = child_command(machine, wd, frozen.disk, ram, frozen.ram_in_file)
    env = shim_env(qemu_cmd[0], ram if frozen.ram_in_file else None)
    child = Machine(attach=None, virtio="")
    child.virtio = machine.virtio
    child.build_dir, child.workdir, child.forkable = machine.build_dir, wd, True
    child.memory_mb, child.disk_file, child.qemu_cmd = machine.memory_mb, disk, qemu_cmd[:-3]
    child.ram_private = frozen.ram_in_file
    child.link_file, child.link_name = machine.link_file, machine.link_name      # the clone's agentd is on the same link
    child.ws_override = "%s-%s%d" % (machine.workspace_id, kind[0], index)
    child.proc = start_process(qemu_cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                               preexec_fn=qemu_child_setup(small_pages="kvm" in qemu_cmd), start_new_session=True, env=qemu_env(env))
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
    com2 = os.path.join(wd, child.link_file)
    deadline = time.monotonic() + 30
    while not (os.path.exists(os.path.join(wd, "qmp.sock")) and os.path.exists(com2)) and time.monotonic() < deadline:
        if child.proc.poll() is not None:
            raise ToolError("the child QEMU exited at start: %s" % child.qemu_fate())
        time.sleep(0.005)
    q = Qmp(os.path.join(wd, "qmp.sock"))
    try:
        if frozen.ram_in_file:
            check_private(child.proc.pid, frozen.ram)
        q.cmd("migrate-set-capabilities", capabilities=[{"capability": "x-ignore-shared", "state": frozen.ram_in_file}])
        q.cmd("migrate-incoming", uri="exec:cat " + shlex.quote(frozen.state))
        _wait_migration_incoming(q)
        t_loaded = time.monotonic()
        q.cmd("cont")
    finally:
        q.close()
    child.agent = AgentClient(parse_address("unix:" + com2))
    child.agent.boot_seq, child.agent.inherited = frozen.boot_seq, frozen.lives      # the guest goes on where it was: no new hello, the same jobs
    from .machine import holds_back
    child.agent.read_ahead = holds_back(child.qemu_cmd, child.link_file)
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
        self.parent_paused = True


def _watch_idle(machine, branch, limit):
    """Aborts a branch nobody has used for `limit` seconds: the parent is paused until then, which must not outlive an
    agent that went away."""
    import threading

    def run():
        while machine.branch is branch:
            time.sleep(min(5.0, max(0.2, limit / 4)))
            last = max(m.last_used for m in machine.family())      # a call to a copy of a copy is use of this branch too
            if time.monotonic() - last > limit and machine.branch is branch:
                try:
                    machine.branch_abort()
                except ToolError:
                    pass
                return
    threading.Thread(target=run, daemon=True, name="fork-idle").start()


def _kill(m):
    """Ends a copy and what was copied from it. A fork or a restore that goes on inside it holds its lock, and would leave VMs that nobody
    reaches: it is waited for. Locks are taken from a VM to its copies, never the other way."""
    m.lock.acquire()
    try:
        m.ended = True
        _end(m)
    finally:
        m.lock.release()


def _end(m):
    for g in list(getattr(m, "children", {}).values()):          # a branch opened inside this child goes with it
        _kill(g)
    m.children, m.branch = {}, None
    for d in getattr(m, "keep_dirs", []):
        shutil.rmtree(d, ignore_errors=True)
    m.keep_dirs = []
    if m.ctx:
        m.ctx.close()
    if m.agent:
        m.agent.close()
    if m.proc is not None and m.proc.poll() is None:
        m.proc.kill()
        m.proc.wait()
    if getattr(m, "stderr_thread", None):
        m.stderr_thread.join(1.0)                                # it closes the pipe
    if m.workdir:
        shutil.rmtree(m.workdir, ignore_errors=True)
    m.proc, m.workdir = None, None


def fork(machine, n, pause_parent=False):
    """Starts n children from the state of `machine` and tells each guest it is a clone. The parent runs on, or with
    pause_parent stays paused until the branch ends (cheaper: no RAM copy). Returns timing data."""
    if machine.branch is not None:
        raise ToolError("a branch is open (%d children); coal_branch_commit or coal_branch_abort first" % len(machine.branch.children))
    if not 1 <= n <= 64:
        raise ToolError("n must be 1..64")
    t0 = time.monotonic()
    frozen = freeze(machine, "b%d" % int(time.time() * 1000), keep_running=not pause_parent)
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
            if frozen.ctx is not None:
                c.ctx = frozen.ctx.for_copy(c.agent, frozen.mounts)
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
            _undo(machine, frozen, spawned, pause_parent)
            raise
    threads = [threading.Thread(target=one, args=(i,)) for i in range(n)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    if errors:
        try:
            _undo(machine, frozen, spawned, pause_parent)
        except ToolError as e:
            errors.append("and the parent does not go on: %s" % e)
        raise ToolError("fork failed: " + "; ".join(errors[:3]))
    machine.branch = Branch(frozen, kids, {"freeze_s": t_frozen - t0, "child_ready_s": times, "total_s": time.monotonic() - t0})
    machine.branch.parent_paused = pause_parent
    machine.children = {c.workspace_id: c for c in kids}
    limit = idle_limit_s()
    if limit > 0:
        _watch_idle(machine, machine.branch, limit)
    return machine.branch.timing


def abort(machine):
    b = machine.branch
    if b is None:
        raise ToolError("no branch is open")
    machine.branch, machine.children = None, {}
    _undo(machine, b.frozen, b.children, b.parent_paused)


def _undo(machine, frozen, children, paused):
    """Ends the children of a fork, whether it was finished or not, removes what they were made of and lets a paused parent go on."""
    for c in children:
        _kill(c)
    _unlink(frozen.state, frozen.ram if frozen.ram_copy else None)
    if paused:
        resume(machine)
        try:
            notify_cloned(machine, machine.generation)   # the parent's clock stood still while it was paused
        except ToolError:
            pass


def commit(machine, workspace_id):
    b = machine.branch
    if b is None:
        raise ToolError("no branch is open")
    keep = machine.children.get(workspace_id)
    if keep is None:
        owner = next((m for m in machine.family() if workspace_id in m.children), None)
        if owner is not None:
            raise ToolError("%s is a child of %s: commit it there first (workspace_id=%s), then commit %s here"
                            % (workspace_id, owner.workspace_id, owner.workspace_id, owner.workspace_id))
        raise ToolError("unknown workspace_id %r; children: %s" % (workspace_id, ", ".join(machine.children)))
    with keep.lock:                                    # as in _kill
        _commit(machine, b, keep)


def _commit(machine, b, keep):
    if keep.branch is not None:
        abort(keep)                                    # a branch still open inside the child ends with the commit; the child may be paused for it
    for c in b.children:
        if c is not keep:
            _kill(c)
    old_agent, old_proc, old_wd = machine.agent, machine.proc, machine.workdir
    if machine.ctx:
        machine.ctx.close()
    if old_agent:
        old_agent.close()
    if old_proc is not None and old_proc.poll() is None:
        old_proc.kill()
        old_proc.wait()
    if old_wd:
        machine.keep_dirs.append(old_wd)               # the child's disk layers and RAM file chain back to it
    for attr in ("proc", "agent", "workdir", "qemu_cmd", "disk_file", "ram_private", "qemu_stderr", "stderr_thread", "generation",
                 "link_file", "link_name", "ctx"):
        setattr(machine, attr, getattr(keep, attr))
    keep.ended, keep.proc, keep.workdir = True, None, None      # a call that still waits for its lock must not fork or restore it
    machine.keep_dirs += keep.keep_dirs
    machine.agent.explain = machine.qemu_fate
    machine.branch, machine.children = None, {}


def _copy_sparse(src, dst):
    p = subprocess.run(["cp", "--sparse=always", src, dst], capture_output=True, text=True)
    if p.returncode:
        raise ToolError("cannot copy the VM's memory: %s" % p.stderr.strip()[-300:])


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
                "link_file": machine.link_file, "link_name": machine.link_name,
                "workdir": machine.workdir, "generation": machine.generation, "boot_seq": frozen.boot_seq, "lives": frozen.lives, "created": time.time(),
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


WD = "@COAL_WORKDIR@"                             # stands for the work directory in a command line taken from a snapshot; part of no path
_SOCK = r"%s/(com2|ttyS1)\.sock,server=on,wait=off" % WD
_MODERN = r"(,disable-legacy=on)?"
# What a forkable VM's command line consists of (Machine.boot): option -> its values, as a pattern. None takes no value.
_KNOWN = {
    "-no-shutdown": None, "-nodefaults": None, "-no-user-config": None, "-snapshot": None,
    "-display": r"none", "-m": r"\d+", "-smp": r"\d+", "-accel": r"kvm|tcg", "-cpu": r"host",
    "-global": r"virtio-mmio\.force-legacy=false", "-append": r"[\w./:= -]+",
    "-pidfile": WD + r"/qemu\.pid", "-serial": r"file:%s/com1\.log|unix:%s" % (WD, _SOCK),
    "-monitor": r"unix:%s/monitor\.sock,server=on,wait=off" % WD, "-qmp": r"unix:%s/qmp\.sock,server=on,wait=off" % WD,
    "-chardev": r"socket,id=\w+,path=%s|null,id=hvc0" % _SOCK,
    "-device": "|".join((r"virtio-blk-(pci|device),drive=root" + _MODERN, r"virtio-serial-(pci|device)(,max_ports=2)?" + _MODERN,
                         r"virtserialport,chardev=\w+,nr=1,name=coal\.agent", r"virtconsole,chardev=\w+(,nr=0)?",
                         r"isa-serial,chardev=com2,index=1", r"virtio-balloon-(pci|device),free-page-reporting=on" + _MODERN,
                         r"virtio-rng-pci" + _MODERN)),
}


def _card(nic):
    m = re.search(r"(?:^|,)model=([\w.-]+)", nic)
    return "none" if nic == "none" else m.group(1) if m else "e1000"


def stored_command(meta, build_dir, virtio=()):
    """The QEMU command line for a snapshot. The stored one says which devices the saved state belongs to and nothing more: the program,
    the paths, the network and COAL_QEMU_ARGS are this gateway's own, and an argument no VM of ours has is refused. The
    snapshot may be from a gateway with another policy, or from somebody else. `virtio`: the devices this gateway gives its VMs."""
    from .machine import MICROVM, accel_args, nic_arg
    extra = os.environ.get("COAL_QEMU_ARGS", "").split()
    old = [str(a).replace(meta["workdir"], WD) for a in meta["cmd"]]
    if extra and old[-len(extra):] != extra:
        raise ToolError("COAL_QEMU_ARGS is %r now, and the snapshot was taken without it: a device in it would not fit the saved state. Set it to "
                        "what it was then, or take the snapshot again" % " ".join(extra))
    old = old[:len(old) - len(extra)]
    name = "qemu-system-x86_64" + ("-microvm" if os.path.basename(old[0]) == "qemu-system-x86_64-microvm" else "")
    qemu = shutil.which(name)
    if qemu is None:
        raise ToolError("%s is not installed; this snapshot needs it" % name)
    out, args, cards = [qemu], iter(old[1:]), 0
    for opt in args:
        val = None if opt in _KNOWN and _KNOWN[opt] is None else next(args, "")
        if opt == "-nic":
            cards += 1
            if val != "none":                                 # none is less than any policy gives
                if _card(nic_arg()) != _card(val):
                    raise ToolError("the snapshot has a network card (%s) and this gateway gives its VMs %s: restore it with the COAL_NIC it "
                                    "was taken with, or take it again" % (_card(val), _card(nic_arg())))
                val = nic_arg()
        elif opt == "-device" and val.startswith("vhost-vsock-pci,"):        # a way to the host's vsock listeners, past the network policy
            if "vsock" not in virtio or val != "vhost-vsock-pci,guest-cid=%d,disable-legacy=on" % virtio["vsock"]:
                raise ToolError("the snapshot has a vsock device (%s) and this gateway does not give its VMs that one: restore it with the "
                                "--virtio it was taken with, or take it again" % val)
        elif opt == "-kernel":
            val = os.path.join(build_dir, "kernel.bin")
        elif opt == "-object" and re.fullmatch(r"memory-backend-file,id=ram0,size=\d+M,mem-path=.+,share=on", val):
            val = re.sub(r"mem-path=.+", "mem-path=%s/ram,share=on" % WD, val)
        elif opt == "-drive" and re.fullmatch(r"file=.+,if=none,id=root,format=qcow2", val):
            val = "file=%s/disk.qcow2,if=none,id=root,format=qcow2" % WD
        elif opt == "-machine" and val in ("pc,memory-backend=ram0", MICROVM + ",memory-backend=ram0"):
            pass
        elif opt not in _KNOWN or (_KNOWN[opt] is not None and not re.fullmatch(_KNOWN[opt], val)):
            raise ToolError("the snapshot was taken with the QEMU argument %r, which this gateway does not use: set COAL_QEMU_ARGS to what it "
                            "was then, or take the snapshot again" % " ".join(a for a in (opt, val) if a))
        if opt == "-accel" and val == "kvm" and "kvm" not in accel_args():
            raise ToolError("the snapshot was taken under KVM, which this gateway does not use now (COAL_ACCEL, /dev/kvm)")
        out += [opt] if val is None else [opt, val]
    if cards != 1:                                            # without one QEMU adds a card of its own, on an open network
        raise ToolError("the snapshot's QEMU command line has %d -nic arguments and every VM of ours has one: take the snapshot again" % cards)
    return out + extra


def check_files(src, ram):
    """The files of a snapshot stand alone, as save() writes them. A link, or a disk image that names a backing file or an external
    data file, would show the guest another file of this host."""
    for name in ("state", "disk.qcow2") + (("ram",) if ram else ()):
        path = os.path.join(src, name)
        if os.path.islink(path) or not os.path.isfile(path):
            raise ToolError("cannot restore: %s of the snapshot is not a regular file" % name)
    with open(os.path.join(src, "disk.qcow2"), "rb") as f:
        head = f.read(80).ljust(80, b"\0")
    magic, version, backing = struct.unpack(">4sIQ", head[:16])
    features = struct.unpack(">Q", head[72:80])[0] if version > 2 else 0
    if magic != b"QFI\xfb" or backing or features & 4:                          # 4: external data file
        raise ToolError("cannot restore: disk.qcow2 of the snapshot is not a qcow2 image that stands alone (it names another file, or "
                        "is something else)")


def load(machine, src):
    """Replaces the running VM (if any) by the one in snapshot directory `src`. Returns seconds to agentd-ready."""
    from .machine import LINK_FILE, SERIAL_FILE, Machine
    with open(os.path.join(src, "meta.json")) as f:
        meta = json.load(f)
    k = os.path.join(machine.build_dir, "kernel.bin")
    if os.path.exists(k) and os.path.getsize(k) != meta["kernel_bytes"]:
        raise ToolError("the kernel changed since this snapshot was taken; it cannot be restored")
    check_files(src, meta["ram_in_file"])
    t0 = time.monotonic()
    shell = Machine(attach=None, virtio="")
    shell.virtio, shell.workdir, shell.memory_mb = machine.virtio, WD, meta["memory_mb"]
    shell.qemu_cmd = stored_command(meta, machine.build_dir, machine.virtio)
    shell.build_dir = machine.build_dir
    shell.link_file = meta.get("link_file", shell.link_file)        # absent in snapshots from before the fallback link
    if shell.link_file not in (LINK_FILE, SERIAL_FILE):
        raise ToolError("the snapshot names an unknown agent link: %r" % shell.link_file)
    shell.link_name = meta.get("link_name", machine.link_name)
    frozen = Frozen(os.path.join(src, "state"), os.path.join(src, "ram") if meta["ram_in_file"] else None,
                    os.path.join(src, "disk.qcow2"), meta["ram_in_file"], meta["memory_mb"], src)
    frozen.boot_seq = meta.get("boot_seq", 0)
    frozen.lives = {str(k): int(n) for k, n in meta.get("lives", {}).items()}       # absent in older snapshots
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
    for attr in ("proc", "agent", "workdir", "qemu_cmd", "disk_file", "ram_private", "qemu_stderr", "stderr_thread", "generation",
                 "link_file", "link_name"):
        setattr(machine, attr, getattr(c, attr))
    machine.forkable = True
    machine.memory_mb = meta["memory_mb"]
    machine.agent.explain = machine.qemu_fate
    return time.monotonic() - t0
