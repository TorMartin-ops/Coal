"""One guest run: QEMU command line, isolation, the guest-time budget and the host watchdog.

Every run gets its own directory (disk overlay, serial log, pidfile), its own process group and exactly one slot of
the admission controller. QEMU is only ever stopped through its own pid; nothing here looks processes up by name.
"""
import atexit
import contextlib
import hashlib
import os
import socket
import re
import shutil
import signal
import subprocess
import tempfile
import threading
import time
from dataclasses import dataclass, field, replace

from . import ext2img, load, slots

DEFAULT_SHIFT = 6                  # 64 ns per instruction: the highest resolution that QEMU can record and replay
BASE_ICOUNT = "shift=%d,sleep=off,align=off"
IO_DELAY = ""                    # coaltest --io-delay US[:SEED]: every guest boots with coal.iodelay= (see kernel_cmdline)
SMP = 1                          # coaltest --smp N: CPUs of every guest run (>1: multi-threaded TCG, no icount, no record/replay)
RTC = "base=2026-01-01T00:00:00,clock=vm"
RESULT = r"exit=(-?\d+) signal=(\d+) timeout=(\d) ns=(\d+)"
MARKER = "@@COALTEST " + RESULT
PANIC = re.compile(r"KERNEL PANIC")
STAMP = re.compile(r"^\[\s*\d+\.\d{3}\] ", re.M)
MARKER_NS = re.compile(r"ns=\d+")
MARKER_KEY = re.compile(r"(@@COALTEST .*) key=[0-9a-f]+")

_live = {}                         # pid -> workdir of every QEMU this process started
_live_lock = threading.Lock()


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def normalize(text):
    """The serial log without what legitimately differs between runs: kernel log time stamps, the guest clock and the key of the
    result line."""
    return MARKER_KEY.sub(r"\1", MARKER_NS.sub("ns=_", STAMP.sub("[ts] ", text.replace("\r", ""))))


def new_key():
    """The key of one run: random, always the same length."""
    return os.urandom(16).hex()


def find_result(text, key):
    """The result line init wrote, as a match, or None. The program under test writes to the same port, and may print a line that
    looks the same; it cannot know the key of the run (the kernel gives it to PID 1 only, after the program has ended), unless
    somebody chose the key and told it. init speaks last, so the last line counts; see also init_result."""
    found = None
    for found in re.finditer(MARKER + " key=" + re.escape(key) + r"\b", text) if key else ():
        pass
    return found


def init_result(workdir):
    """What init told the kernel about the program, as a match with the groups of find_result, or None. It comes by QEMU's debug console
    (port 0xE9), which the kernel writes for PID 1 only, so nothing that runs in the guest can say it, whatever it knows."""
    try:
        with open(os.path.join(workdir, "result.log"), encoding="ascii", errors="replace") as f:
            return re.fullmatch(RESULT + "\n", f.read())
    except OSError:
        return None


def qemu_binary():
    return shutil.which("qemu-system-x86_64")


def qemu_version():
    try:
        out = subprocess.run([qemu_binary(), "--version"], capture_output=True, text=True).stdout
        return out.splitlines()[0]
    except (OSError, TypeError, IndexError):
        return "unknown"


@dataclass
class GuestSpec:
    """What to boot and what to run in it."""
    argv: list                     # program and arguments run by init (coal.test=)
    memory_mb: int = 128
    profile: str = "virtio"        # virtio | ide | microvm
    fs: str = "ext2"               # root file system: ext2 | fat (the FAT image is the pristine one of Build.fat_disk)
    fsck: bool = True              # ext2: the image must pass e2fsck -fn and be marked clean after the guest powered off
    net: bool = False
    budget_s: int = 120            # guest seconds
    cmdline: list = field(default_factory=list)
    accel: str = "tcg"             # tcg (deterministic) | kvm (fast, not repeatable)
    files: dict = field(default_factory=dict)    # guest path -> bytes, copied onto the private copy of the disk image
    image: object = None           # optional function(base disk path) -> path of the disk image to boot instead
    key: str = ""                  # proves that the result line is init's (see find_result); empty: run_guest makes one
    start: str = RTC               # -rtc: the guest's clock at power-on
    append: str = ""               # the whole kernel command line, for a kernel that is not Coal's; its image is a RAM root (see verdict.py of the gateway)
    log_writes: str = ""           # path: QEMU's blklogwrites records every write and flush of the disk there (crash suite)


@dataclass
class GuestResult:
    verdict: str                   # PASS | FAIL | TIMEOUT | CRASH | PANIC | WATCHDOG
    detail: str = ""
    exit_code: int = None
    serial: str = ""
    guest_ns: int = 0
    host_s: float = 0.0
    qemu_argv: list = field(default_factory=list)
    workdir: str = ""
    shift: int = DEFAULT_SHIFT
    disk: str = ""                 # the image QEMU was given (a private copy; kept with keep=True or when it failed e2fsck)
    fsck: str = ""                 # what e2fsck found on that image, empty when it is consistent or not checked
    from_init: bool = False        # the result came by init's own channel (see init_result); a kernel from before it has only the result line
    icount: int = None             # guest instructions executed when the guest powered off (final_icount runs of a record/replay)

    @property
    def guest_insn(self):
        """Guest instructions the run was long enough for: guest time over the clock's ns per instruction."""
        return self.guest_ns >> self.shift

    @property
    def output_hash(self):
        return hashlib.sha256(normalize(self.serial).encode("utf-8", "replace")).hexdigest()[:16]


def with_files(disk, files, out, fs="ext2"):
    """A private copy of the disk image with `files` (guest path -> bytes) added; the original is never touched."""
    subprocess.run(["cp", "--sparse=always", disk, out], check=True)
    if fs == "ext2":
        ext2img.inject(out, files)
        return out
    dirs = set()
    for p in files:                                 # every ancestor, shallowest first: mmd does not create parents
        parts = os.path.dirname(p).strip("/").split("/")
        dirs.update("/" + "/".join(parts[:i + 1]) for i in range(len(parts)) if parts[0])
    dirs = sorted(dirs, key=lambda d: (d.count("/"), d))
    for d in dirs:
        subprocess.run(["mmd", "-i", out, "::" + d], stderr=subprocess.DEVNULL)      # exists already: fine
    for path, data in files.items():
        src = os.path.join(os.path.dirname(out), "inject.tmp")
        with open(src, "wb") as f:
            f.write(data)
        subprocess.run(["mcopy", "-o", "-i", out, src, "::" + path], check=True)
        os.unlink(src)
    return out


SMP_BUDGET_CAP = 4.0


def effective_budget(spec):
    """Guest seconds the kernel's watchdog allows. With --smp N the guest clock is the host clock (MTTCG, no icount): N guest CPUs on fewer
    host cores run slower by N / cores, and a busy host slows them further (load.scale()), so the budget grows by both, at most 4 times: a
    larger budget would hide a real hang for too long. (The host watchdog in run_guest scales its own, wall-clock limit by load.scale() from
    spec.budget_s, not from this value; the kernel's stall dumper does not look at the budget at all.)"""
    if SMP <= 1:
        return spec.budget_s
    return int(spec.budget_s * min(SMP_BUDGET_CAP, max(1.0, SMP / float(os.cpu_count() or 1)) * max(1.0, load.scale())))


def kernel_cmdline(spec, seed):
    words = (["coal.key=" + spec.key] if spec.key else []) + ["root=%s" % ("hda" if spec.profile == "ide" else "vda")] + (["rootfstype=fat"] if spec.fs == "fat" else []) + [
             "coal.seed=%d" % seed,
             "coal.budget=%d" % effective_budget(spec), "coal.test=" + ",".join(spec.argv)] + list(spec.cmdline)
    if IO_DELAY and SMP <= 1 and not any(w.startswith("coal.iodelay=") for w in words):
        # virtio-blk requests cost a fixed guest time instead of the host's: the run no longer depends on host I/O latency
        words.append("coal.iodelay=" + IO_DELAY)
    if spec.profile == "microvm":
        words.append("virtio_mmio.device=512@0xfeb02e00:28")
    return words


# A recording keeps its root disk in guest RAM (qemu -initrd, the kernel's "ram" device): QEMU 8.2's blkreplay hangs a
# recording at the first guest disk read, and a RAM disk has no host I/O to order. The failing run itself stays on virtio-blk.
RAM_ROOT_FOR_RECORD = True


def build_args(spec, kernel, disk, workdir, seed, mode="run", rrfile=None, shift=DEFAULT_SHIFT, gdb=False, persist=False,
               ram_root=False):
    """QEMU argument vector (without the binary). `mode` is run, record or replay.

    The disk is always attached through blkreplay, in every mode, so the device topology of a recorded run is the
    topology of the run it reproduces. Recordings use a snapshot overlay, so a replay starts from the same disk; with
    `persist` the image is the run's private copy and keeps what the guest wrote. record/replay needs sleep=on; QEMU
    hangs with sleep=off. `ram_root` puts the root disk in guest RAM in a plain run too (as for a recording): no host
    block I/O, whose completion time would otherwise make two runs of one seed differ."""
    cmdline = kernel_cmdline(spec, seed)
    smp = SMP if mode == "run" else 1
    if smp > 1:
        cmdline.append("coal.smp=%d" % smp)
    machine = ["-machine", "pc"]
    memory = spec.memory_mb
    if spec.append:
        cmdline = [spec.append]
    ram_root = (ram_root or (RAM_ROOT_FOR_RECORD and mode != "run")) and spec.profile != "microvm" and spec.fs == "ext2" and not persist
    if ram_root:                                            # no host block device at all
        cmdline = ["root=ram" if w.startswith("root=") else w for w in cmdline]
        memory += ((os.path.getsize(disk) if os.path.exists(disk) else 0) + (1 << 20) - 1) >> 20
    if ram_root:
        drive = ["-initrd", disk]
    elif spec.log_writes and persist:
        open(spec.log_writes, "wb").close()                 # blklogwrites opens the log, it does not create it
        drive = ["-drive", "driver=blklogwrites,if=none,id=img-direct,file.driver=file,file.filename=%s,"
                 "log.driver=file,log.filename=%s,log-sector-size=512" % (disk, spec.log_writes)]
    else:
        drive = ["-drive", "file=%s,if=none,%sid=img-direct,format=raw" % (disk, "" if persist else "snapshot=on,")]
    if not ram_root:
        drive += ["-drive", "driver=blkreplay,if=none,image=img-direct,id=img"]
    if ram_root:
        pass
    elif spec.profile == "ide":
        drive += ["-device", "ide-hd,drive=img,bus=ide.0,unit=0"]
    elif spec.profile == "virtio":
        drive += ["-device", "virtio-blk-pci,drive=img,disable-legacy=on"]
    elif spec.profile == "microvm":
        machine = ["-machine", "microvm", "-global", "virtio-mmio.force-legacy=false"]
        drive += ["-device", "virtio-blk-device,drive=img"]
    else:
        raise ValueError("unknown profile %r" % spec.profile)
    monitor = ["-monitor", "unix:%s,server,nowait" % os.path.join(workdir, "mon.sock")]
    args = ["-display", "none"] + monitor + ["-m", str(memory), "-smp", str(smp), "-no-reboot"] + machine
    args += ["-kernel", kernel, "-append", " ".join(cmdline), "-rtc", spec.start,
             "-serial", "file:" + os.path.join(workdir, "serial.log"), "-pidfile", os.path.join(workdir, "qemu.pid"),
             "-debugcon", "file:" + os.path.join(workdir, "result.log")]
    args += drive
    args += ["-nic", "user,model=e1000,restrict=on"] if spec.net else ["-nic", "none"]
    if spec.accel == "kvm":
        return args + ["-accel", "kvm", "-cpu", "host"]
    if smp > 1:                                             # MTTCG cannot do icount: guest time follows the host
        return args + ["-accel", "tcg,thread=multi"] + (["-s", "-S"] if gdb else [])
    args += ["-accel", "tcg,thread=single"]
    if mode == "run":
        args += ["-icount", BASE_ICOUNT % shift]
    else:
        args += ["-icount", "shift=%d,rr=%s,rrfile=%s" % (shift, mode, rrfile)]
    if gdb:
        args += ["-s", "-S"]
    return args


STALL_S = 120.0                    # QEMU that neither runs nor writes to the serial port this long is hung


def _cpu_ticks(pid):
    """utime + stime of the process in clock ticks, or None when it is gone."""
    try:
        with open("/proc/%d/stat" % pid) as f:
            fields = f.read().rsplit(")", 1)[1].split()
        return int(fields[11]) + int(fields[12])
    except (OSError, IndexError, ValueError):
        return None


class Progress:
    """Tells a hung QEMU from a slow one: it hangs when its CPU time and the serial log both stand still."""

    def __init__(self, pid, limit_s):
        self.pid, self.limit_s = pid, limit_s
        self.last = (None, 0)
        self.since = time.monotonic()

    def stalled(self, serial_size):
        cur = (_cpu_ticks(self.pid), serial_size)
        now = time.monotonic()
        if cur != self.last:
            self.last, self.since = cur, now
        return now - self.since > self.limit_s


def _host_stacks(pid, out):
    """Where a hung QEMU waits: the stacks of its threads, kept next to the serial log."""
    if shutil.which("gdb"):
        with contextlib.suppress(OSError, subprocess.SubprocessError), open(out, "w") as f:
            subprocess.run(["gdb", "-batch", "-p", str(pid), "-ex", "thread apply all bt 12"], stdout=f,
                           stderr=subprocess.STDOUT, timeout=60)


def _kill_group(pid, sig):
    try:
        os.killpg(pid, sig)                  # the group QEMU leads (start_new_session): only our own processes
    except (ProcessLookupError, PermissionError):
        pass


def _cleanup_all():
    with _live_lock:
        pids = list(_live)
    for pid in pids:
        _kill_group(pid, signal.SIGKILL)


atexit.register(_cleanup_all)


def _stop(proc):
    """Ends QEMU through its own pid: SIGTERM, then SIGKILL after two seconds."""
    if proc.poll() is None:
        _kill_group(proc.pid, signal.SIGTERM)
        try:
            proc.wait(2)
        except subprocess.TimeoutExpired:
            _kill_group(proc.pid, signal.SIGKILL)
            proc.wait()


HOST_MARGIN_S = 120          # boot, the result line, the dump
HOST_SCALE_CAP = 4.0          # the cap of the guest budget's own scaling: more would hide a hang for too long


def host_limit_s(spec):
    """Host seconds after which a guest that has not given its result is hung: its guest budget, stretched by host load and by
    more vCPUs than cores (at most HOST_SCALE_CAP times), plus a margin. A hung kernel cannot enforce its own budget (init does
    it, in user mode), so the host does: it dumps the guest (gdb, NMI), kills it and reports TIMEOUT."""
    smp = max(1.0, SMP / float(os.cpu_count() or 1)) if SMP > 1 else 1.0
    return spec.budget_s * min(HOST_SCALE_CAP, max(1.0, load.scale(), smp * load.scale())) + HOST_MARGIN_S


def monitor_cmd(sock, command, timeout=10.0):
    """One command on a QEMU human monitor socket; its output."""
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(timeout)
        s.connect(sock)
        buf = b""
        while not buf.rstrip().endswith(b"(qemu)"):
            chunk = s.recv(4096)
            if not chunk:
                break
            buf += chunk
        s.sendall(command.encode() + b"\n")
        out = b""
        while not out.rstrip().endswith(b"(qemu)"):
            chunk = s.recv(65536)
            if not chunk:
                break
            out += chunk
        return out.decode("utf-8", "replace")


def gdb_dump(sock, kernel, timeout=90):
    """Every vCPU of a hung guest from outside: registers and kernel backtrace through QEMU's gdb stub, symbols from `kernel`
    (the image that runs). Without gdb: the monitor's register dump. Never raises; says why when it cannot."""
    try:
        if not shutil.which("gdb"):
            return "--- QEMU: every vCPU's registers (no gdb on this host)\n" + monitor_cmd(sock, "info registers -a")
        with socket.socket() as p:
            p.bind(("127.0.0.1", 0))
            port = p.getsockname()[1]
        monitor_cmd(sock, "gdbserver tcp:127.0.0.1:%d" % port)
        script = ["set pagination off", "set confirm off", "target remote 127.0.0.1:%d" % port, "info threads",
                  "thread apply all info registers rip rsp eflags", "thread apply all bt 25", "detach"]
        r = subprocess.run(["gdb", "-q", "-batch", "-nx"] + sum((["-ex", c] for c in script), []) + [kernel],
                           capture_output=True, text=True, timeout=timeout)
        return "--- gdb: every vCPU (QEMU gdb stub)\n" + (r.stdout + r.stderr).strip()
    except (OSError, subprocess.SubprocessError) as e:
        return "--- gdb: not available (%s)" % e


def _inject_nmi(workdir, serial, wait_s=15.0):
    """Asks QEMU (monitor socket) to raise an NMI: the kernel's handler prints a stall dump. Waits for it to appear."""
    sock = os.path.join(workdir, "mon.sock")
    try:
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(5)
            s.connect(sock)
            s.recv(4096)
            s.sendall(b"nmi\n")                  # HMP: "nmi" ("inject-nmi" is QMP and unknown here)
            time.sleep(0.2)
    except OSError:
        return
    end = time.monotonic() + wait_s
    while time.monotonic() < end:
        with open(serial, "rb") as f:
            if b"STALL DUMP end" in f.read():
                return
        time.sleep(0.25)


def _query_icount(sock_path):
    """The instruction counter of a paused record/replay QEMU (QMP query-replay), or None."""
    import json
    try:
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(10)
            s.connect(sock_path)
            f = s.makefile("rw")
            f.readline()
            for cmd in ({"execute": "qmp_capabilities"}, {"execute": "query-replay"}):
                f.write(json.dumps(cmd) + "\n")
                f.flush()
                while True:
                    r = json.loads(f.readline())
                    if "return" in r or "error" in r:
                        break
            return r.get("return", {}).get("icount")
    except (OSError, ValueError):
        return None


def run_guest(spec, kernel, disk, seed, mode="run", rrfile=None, shift=DEFAULT_SHIFT, workdir=None,
              keep=False, slot=None, wall_s=None, final_icount=False, ram_root=False):
    """Boots one guest, waits for its result line and returns a GuestResult.

    The guest enforces spec.budget_s in guest time. The host watchdog (wall_s, default generous and scaled by host
    load) only catches a guest that stopped making progress at all, such as a hung kernel without timers. `ram_root`: the
    root disk in guest RAM (see build_args); what the guest writes is then not kept and not checked."""
    if not spec.key:
        spec = replace(spec, key=new_key())
    if spec.image:
        disk = spec.image(disk)         # built before the slot is taken: it is host work, not a guest
    own_slot = slot is None
    slot = slot or slots.acquire("guest")
    created = workdir is None
    workdir = workdir or tempfile.mkdtemp(prefix="coal-tk-")
    os.makedirs(workdir, exist_ok=True)
    persist = mode == "run" and not ram_root
    if spec.files or persist:
        disk = with_files(disk, spec.files, os.path.join(workdir, "root.img"), spec.fs)
    args = build_args(spec, kernel, disk, workdir, seed, mode, rrfile, shift, persist=persist, ram_root=ram_root)
    qmp_sock = os.path.join(workdir, "qmp.sock")
    if final_icount and mode != "run":              # stop at power-off instead of exiting, so the counter can be read
        args += ["-action", "shutdown=pause", "-qmp", "unix:%s,server=on,wait=off" % qmp_sock]
    binary = qemu_binary()
    if binary is None:
        slot.release()
        return GuestResult("CRASH", "qemu-system-x86_64 is not installed", workdir=workdir)
    prefix = ["setpriv", "--pdeathsig", "KILL"] if shutil.which("setpriv") else []
    env = {k: os.environ[k] for k in ("PATH", "HOME", "LANG", "LD_LIBRARY_PATH", "QEMU_MODULE_DIR") if k in os.environ}   # not our secrets
    env["TMPDIR"] = workdir                        # the snapshot overlay lives and dies in the run directory
    serial = os.path.join(workdir, "serial.log")
    for name in (serial, os.path.join(workdir, "result.log")):
        open(name, "w").close()
    t0 = time.monotonic()
    deadline = t0 + (wall_s * load.scale() if wall_s else host_limit_s(spec))
    errlog = open(os.path.join(workdir, "qemu.stderr"), "w")  # noqa: SIM115  closed in the finally below
    proc = subprocess.Popen(prefix + [binary] + args, stdin=subprocess.DEVNULL, stdout=errlog, stderr=errlog,
                            env=env, start_new_session=True)
    with _live_lock:
        _live[proc.pid] = workdir
    verdict, detail, text, grace_end = None, "", "", None
    progress = Progress(proc.pid, STALL_S * load.scale())
    try:
        while True:
            try:
                proc.wait(0.1)
                alive = False
            except subprocess.TimeoutExpired:
                alive = True
            with open(serial, "rb") as f:
                text = f.read().decode("utf-8", "replace")
            if find_result(text, spec.key) and alive and grace_end is None:
                grace_end = time.monotonic() + 3.0      # powered off by the guest, or stopped here (microvm)
            if PANIC.search(text):
                time.sleep(1.0)                         # the stack trace follows the panic line
                verdict, detail = "PANIC", "kernel panic"
                break
            if not alive or (grace_end and time.monotonic() > grace_end):
                break
            if alive and progress.stalled(len(text)):
                _host_stacks(proc.pid, os.path.join(workdir, "qemu.stacks"))
                _inject_nmi(workdir, serial)            # the guest's own view: what every thread waits for
                with open(serial, "rb") as f:
                    text = f.read().decode("utf-8", "replace")
                verdict, detail = "WATCHDOG", "QEMU made no progress for %.0f s (no CPU time, no serial output; mode %s)" % (
                    progress.limit_s, mode)
                break
            if time.monotonic() > deadline:              # hung: dump it from outside, then from inside, then kill it
                dump = gdb_dump(os.path.join(workdir, "mon.sock"), kernel)
                with open(os.path.join(workdir, "hang.gdb"), "w") as f:
                    f.write(dump)
                _inject_nmi(workdir, serial)            # the kernel dumps every thread's state into the serial log
                with open(serial, "ab") as f:
                    f.write(("\n" + dump + "\n").encode())
                with open(serial, "rb") as f:
                    text = f.read().decode("utf-8", "replace")
                verdict, detail = "TIMEOUT", "no result within %.0f s of host time: hung (host-side limit for a guest budget of %d s, " \
                                  "load scale %.1f); gdb and NMI dumps in the log" % (deadline - t0, spec.budget_s, load.scale())
                break
    finally:
        icount = _query_icount(qmp_sock) if final_icount and mode != "run" and proc.poll() is None else None
        exited = proc.poll() is not None           # powered off by the guest: its file system was shut down
        _stop(proc)
        errlog.close()
        with _live_lock:
            _live.pop(proc.pid, None)
        if own_slot:
            slot.release()
    host_s = time.monotonic() - t0
    with open(serial, "rb") as f:
        text = f.read().decode("utf-8", "replace")
    told = init_result(workdir)
    m = told or find_result(text, spec.key)
    guest_ns = int(m.group(4)) if m else 0
    if verdict is None:
        if not m:
            with open(os.path.join(workdir, "qemu.stderr"), errors="replace") as f:
                err = f.read().strip().splitlines()
            verdict, detail = "CRASH", "no result line (QEMU %s)%s%s" % (
                "exited %s" % proc.returncode, "; " + err[-1] if err else "",
                "; a line without this run's key was printed: by the program, or by a kernel or init older than the key" if re.search(MARKER, text) else "")
        elif m.group(3) == "1":
            verdict, detail = "TIMEOUT", "guest budget of %d s exceeded" % effective_budget(spec)
        elif m.group(1) == "0":
            verdict = "PASS"
        else:
            verdict = "FAIL"
            detail = "exit %s signal %s" % (m.group(1), m.group(2))
    res = GuestResult(verdict, detail, int(m.group(1)) if m else None, text, guest_ns, host_s, args, workdir, shift, disk)
    res.icount, res.from_init = icount, told is not None
    if persist and spec.fs == "ext2" and spec.fsck and exited and verdict in ("PASS", "FAIL"):
        res.fsck = ext2img.check(disk) or ""
        if res.fsck:
            res.verdict, res.detail = "FAIL", res.fsck
            keep = True                            # the damaged image stays for inspection
    if created and not keep:
        res.workdir = ""
        shutil.rmtree(workdir, ignore_errors=True)
    return res
