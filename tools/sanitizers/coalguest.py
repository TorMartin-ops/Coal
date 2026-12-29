"""Boot a Coal OS build in QEMU and talk to agentd; shared by the sanitizer suite and the fuzzer.

Plain module, JSON-friendly results. It does not take the host-wide guest slot itself: run the
calling script under `flock /tmp/coal-testkit-$(id -u)/0 ...` (one guest at a time on the shared host).
"""
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "coal-gateway"))
from coal_gateway.agent import AgentClient          # noqa: E402
from coal_gateway.errors import AgentError, ToolError  # noqa: E402
from coal_gateway.transport import parse_address    # noqa: E402

# Lines that mean the kernel found something: a panic, a sanitizer report, a lock-checker report.
BUG_RE = re.compile(r"KERNEL PANIC|\*\*\* KERNEL|BUG: |UBSAN: |KSAN: |LOCKDEP: |KFENCE: |stack smashing|"
                    r"Unhandled exception|General Protection")
FATAL_RE = re.compile(r"KERNEL PANIC|\*\*\* KERNEL PANIC|stack smashing")

LATE_DUMP_AT = 0.7                      # of a command's time: it is still running then, a healthy one is long done


class GuestDied(Exception):
    pass


class GuestTimeout(GuestDied):
    """A command got no answer within its host-time limit: the guest is hung. `dump` holds what was collected before QEMU was
    killed (every vCPU's registers and kernel backtrace from gdb, then the kernel's own NMI dump)."""

    def __init__(self, msg, dump=""):
        super().__init__(msg)
        self.dump = dump


HOST_MARGIN_S = 60          # boot noise, agentd's own reply time, the dump
HOST_SCALE_CAP = 4.0        # the same cap as the guest budget of coaltest (qemu.SMP_BUDGET_CAP): more would hide a hang for too long


def timeout_scale():
    try:
        return max(1.0, float(os.environ.get("COAL_TIMEOUT_SCALE", "1")))
    except ValueError:
        return 1.0


def host_limit(guest_s):
    """Host seconds to wait for a command whose limit inside the guest is guest_s: guest time runs slower than host time on a busy
    host or with more vCPUs than cores (COAL_TIMEOUT_SCALE, set by coaltest), capped, plus a margin. Past it the guest is hung:
    a hung kernel cannot enforce its own limit, so the host has to."""
    return guest_s * min(HOST_SCALE_CAP, timeout_scale()) + HOST_MARGIN_S




def _die_with_parent():
    try:
        import ctypes
        ctypes.CDLL("libc.so.6").prctl(1, 9)        # PR_SET_PDEATHSIG, SIGKILL
    except OSError:
        pass


class Guest:
    def __init__(self, build_dir, cmdline="", memory_mb=256, workdir=None, extra_args=(), snapshot=True,
                 disk=None, qcow=False):
        self.build_dir = build_dir
        self.cmdline = cmdline
        self.memory_mb = memory_mb
        self.extra_args = list(extra_args)
        self.snapshot = snapshot
        self.disk = disk or os.path.join(build_dir, "disk.img")
        self.qcow = qcow
        self.workdir = workdir or tempfile.mkdtemp(prefix="coalguest-")
        self.proc = None
        self.agent = None
        self.pidfile = os.path.join(self.workdir, "qemu.pid")
        self.log_path = os.path.join(self.workdir, "com1.log")
        self.com2 = os.path.join(self.workdir, "com2.sock")
        self.monitor_path = os.path.join(self.workdir, "monitor.sock")
        self.boot_seconds = None
        self.smp = int(os.environ.get("COAL_SMP") or 1)
        self._scan_pos = 0                              # panic_line(): how far the serial log has been read
        self._panic = None

    def check_cpus(self):
        """A guest asked to have N CPUs must say it has them: a green run on one CPU would test nothing."""
        with open(self.log_path, errors="replace") as f:
            m = re.search(r"smp: (\d+) of (\d+) CPUs up", f.read())
        if not m or int(m.group(1)) != self.smp or int(m.group(2)) != self.smp:
            raise GuestDied("asked for %d CPUs, the guest reports %s" % (self.smp, m.group(0) if m else "no smp line"))

    # -- life cycle -----------------------------------------------------------------------------
    def command(self):
        cmd = ["qemu-system-x86_64", "-display", "none", "-m", str(self.memory_mb), "-cpu", "max",
               "-pidfile", self.pidfile, "-monitor", "unix:%s,server=on,wait=off" % self.monitor_path,
               "-serial", "file:" + self.log_path,
               "-serial", "unix:%s,server=on,wait=off" % self.com2,
               "-kernel", os.path.join(self.build_dir, "kernel.bin"),
               "-append", ("root=vda " + self.cmdline).strip(),
               "-drive", "file=%s,format=%s,if=none,id=root" % (self.disk, "qcow2" if self.qcow else "raw"),
               "-device", "virtio-blk-pci,drive=root,disable-legacy=on",
               "-nic", "user,model=e1000", "-no-reboot"]
        if self.snapshot and not self.qcow:
            cmd.append("-snapshot")
        if self.smp > 1:                                            # multi-threaded TCG: no icount
            cmd += ["-smp", str(self.smp), "-accel", "tcg,thread=multi"]
            cmd[cmd.index("-append") + 1] += " coal.smp=%d" % self.smp
        return cmd + self.extra_args

    def start(self):
        open(self.log_path, "wb").close()
        self.proc = subprocess.Popen(self.command(), stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.PIPE, preexec_fn=_die_with_parent)
        self.t0 = time.monotonic()

    def connect(self, timeout=90):
        end = time.monotonic() + timeout
        while not os.path.exists(self.com2):
            if not self.alive() or time.monotonic() > end:
                raise GuestDied("QEMU did not create COM2: " + self.tail(15))
            time.sleep(0.05)
        self.agent = AgentClient(parse_address("unix:" + self.com2))
        if not self.agent.wait_ready(max(1.0, end - time.monotonic()), self.alive):
            raise GuestDied("agentd did not answer: " + self.tail(25))
        self.boot_seconds = time.monotonic() - self.t0
        if self.smp > 1:
            self.check_cpus()

    def boot(self, timeout=120):
        self.start()
        self.connect(timeout)
        return self

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def stop(self):
        if self.agent:
            self.agent.close()
            self.agent = None
        if self.proc and self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        if self.proc and self.proc.stderr:
            self.proc.stderr.close()

    def cleanup(self):
        self.stop()
        shutil.rmtree(self.workdir, ignore_errors=True)

    # -- running things -------------------------------------------------------------------------
    def panic_line(self):
        """The serial log line where the kernel panicked, or None. Reads on from where the last call stopped."""
        if self._panic is None:
            try:
                with open(self.log_path, "rb") as f:
                    f.seek(self._scan_pos)
                    data = f.read()
            except OSError:
                return None
            cut = data.rfind(b"\n") + 1                # whole lines only: the rest is read next time
            self._scan_pos += cut
            for line in data[:cut].decode("utf-8", "replace").splitlines():
                if FATAL_RE.search(line):
                    self._panic = line.strip()
                    break
        return self._panic

    def run(self, cmd, timeout=60, host_timeout=None):
        """exec through agentd; returns the agentd response dict (stdout, exit_code, ...). `timeout` is enforced in the guest
        (guest seconds); `host_timeout` (default host_limit(timeout)) on the host: past it the guest is dumped and killed and
        GuestTimeout is raised. Raises GuestDied when the guest dies, and when the kernel panics: the serial log is watched
        while the command runs, and a panic ends the wait within seconds (a CPU halted by a panic used to leave the others
        waiting for it, and the run waited for the host limit, 20 minutes at 4 CPUs)."""
        limit = host_timeout if host_timeout is not None else host_limit(timeout)
        t0 = time.monotonic()
        cancel, done = threading.Event(), threading.Event()
        self.late_dump = ""

        def watch():
            late = t0 + timeout * LATE_DUMP_AT
            while not done.wait(0.5):
                if self.panic_line():
                    cancel.set()
                    return
                if time.monotonic() > late:         # what the command is doing while it still runs: agentd kills it at the limit
                    late = float("inf")
                    self.late_dump = self.threads_dump()
                    if not done.wait(3):            # a second look tells what moves from what does not
                        self.late_dump += "\n" + self.threads_dump()
        if self.panic_line():
            cancel.set()
        else:
            threading.Thread(target=watch, daemon=True).start()
        try:
            return self.agent.request("exec", timeout=limit / timeout_scale(), cancel=cancel, cmd=cmd, timeout_ms=int(timeout * 1000))
        except ToolError as e:
            if self.panic_line():
                raise GuestDied("kernel panic: %s | %s" % (self.panic_line(), self.tail(15)))
            if not str(e).startswith("no answer from agentd") or not self.alive():
                raise GuestDied("%s | %s" % (e, self.tail(15)))
            waited = time.monotonic() - t0
            dump = self.hang_dump()
            self.stop()
            raise GuestTimeout("no answer within %.0f s of host time (limit %.0f s for %s s of guest time): the guest is hung, "
                               "dumped and killed" % (waited, limit, timeout), dump)
        except AgentError as e:
            if self.panic_line():
                raise GuestDied("kernel panic: %s | %s" % (self.panic_line(), self.tail(15)))
            raise GuestDied("%s | %s" % (e, self.tail(15)))
        finally:
            done.set()

    def threads_dump(self, wait=5):
        """The kernel's dump of every thread (NMI) and the CPUs' registers, from a guest that goes on running. Never raises."""
        n = len(self.log())
        try:
            regs = [l for l in self.monitor("info registers -a").splitlines() if re.match(r"\s*(CPU#|RIP=)", l)]
            self.monitor("nmi")
            end = time.monotonic() + wait
            while time.monotonic() < end and "STALL DUMP end" not in self.log()[n:]:
                time.sleep(0.25)
        except OSError as e:
            return "--- no thread dump: %s" % e
        return "--- threads %d s after the start of the guest, the command still running\n%s\n%s" % (time.monotonic() - self.t0, "\n".join(regs), self.log()[n:].strip())

    def hang_dump(self, gdb_timeout=90):
        """What a hung guest is doing, collected from outside (it cannot be asked): every vCPU's registers and kernel backtrace
        through QEMU's gdb stub (symbols from kernel.bin, the image that runs), then the kernel's own dump of every thread
        (inject-nmi). Never raises; whatever could not be collected says why."""
        sys.path.insert(0, os.path.join(HERE, "..", "testkit"))
        from testkit.qemu import gdb_dump           # the same dump as a hung guest test of coaltest
        parts = [gdb_dump(self.monitor_path, os.path.join(self.build_dir, "kernel.bin"))]
        n = len(self.log())
        try:
            self.monitor("cont")                       # a guest stopped from outside must run to take the NMI
            self.monitor("nmi")                         # HMP: "nmi" (inject-nmi is the QMP name)
            end = time.monotonic() + 15
            while time.monotonic() < end and "STALL DUMP end" not in self.log()[n:]:
                time.sleep(0.25)
            parts.append("--- kernel log after inject-nmi\n" + (self.log()[n:].strip() or "(nothing: the kernel did not take the NMI)"))
        except OSError as e:
            parts.append("--- inject-nmi: not available (%s)" % e)
        return "\n".join(parts)

    def log(self):
        try:
            with open(self.log_path, "rb") as f:
                return f.read().decode("utf-8", "replace")
        except OSError:
            return ""

    def tail(self, n=30):
        return "\n".join([l for l in self.log().splitlines() if l.strip()][-n:])

    def monitor(self, command, timeout=10.0):
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(timeout)
        try:
            s.connect(self.monitor_path)
            buf = b""
            while not buf.rstrip().endswith(b"(qemu)"):
                buf += s.recv(4096)
            s.sendall(command.encode() + b"\n")
            out = b""
            while not out.rstrip().endswith(b"(qemu)"):
                chunk = s.recv(65536)
                if not chunk:
                    break
                out += chunk
            return out.decode("utf-8", "replace")
        finally:
            s.close()


def bug_lines(log):
    """Sanitizer or panic reports in a serial log, as a list of lines."""
    return [l for l in log.splitlines() if BUG_RE.search(l)]
