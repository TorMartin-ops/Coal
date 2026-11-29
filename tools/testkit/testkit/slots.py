"""Host-wide admission control: a flock-based semaphore every QEMU start must pass.

The slots are the files /tmp/coal-testkit/slots/0 .. N-1 (N = max(1, nproc - 1), or $COAL_TESTKIT_SLOTS). A guest
takes an exclusive flock on a free slot file for the whole life of its QEMU: a non-blocking try over all slots, then a
blocking wait on slot 0. `flock /tmp/coal-testkit/slots/0 CMD` is therefore a valid way to take part from a shell.

A process tree holds one slot. coaltest sets COAL_TESTKIT_SLOT_HELD for the test it started, so a tool that is
itself admitted (the gateway) does not queue for a second slot and deadlock on a one-slot host. This module imports
nothing from the rest of the kit so that other tools can use it.
"""
import contextlib
import errno
import fcntl
import json
import os
import time

HELD_ENV = "COAL_TESTKIT_SLOT_HELD"
DEFAULT_LEASE_S = int(os.environ.get("COAL_TESTKIT_LEASE", "1800"))      # longest a holder should keep a slot


def slot_dir():
    return os.environ.get("COAL_TESTKIT_SLOT_DIR", "/tmp/coal-testkit/slots")


def slot_count():
    try:
        return max(1, int(os.environ["COAL_TESTKIT_SLOTS"]))
    except (KeyError, ValueError):
        return max(1, (os.cpu_count() or 2) - 1)


def _open_slot(n):
    path = os.path.join(slot_dir(), str(n))
    os.makedirs(slot_dir(), exist_ok=True)
    for d in (os.path.dirname(slot_dir()), slot_dir()):
        with contextlib.suppress(OSError):
            os.chmod(d, 0o1777)                  # shared by every user of the host
    fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o666)
    with contextlib.suppress(OSError):
        os.fchmod(fd, 0o666)
    return fd


class Slot:
    """An admission ticket. Release it (or use it as a context manager) when QEMU is gone."""

    def __init__(self, fd, index, waited):
        self.fd, self.index, self.waited = fd, index, waited

    def release(self):
        if self.fd is not None:
            with contextlib.suppress(OSError):
                os.ftruncate(self.fd, 0)
            os.close(self.fd)                    # closing drops the flock
            self.fd = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.release()


class _Inherited(Slot):
    """The parent process already holds a slot for this tree; nothing to take and nothing to release."""

    def __init__(self):
        super().__init__(None, int(os.environ[HELD_ENV] or 0), 0.0)


def _declare(slot, label, lease_s):
    """Writes who holds the slot into its file: pid, start time, label and the longest lease the holder declares."""
    info = {"pid": os.getpid(), "start": time.time(), "label": label, "lease_s": lease_s, "cmd": " ".join(os.sys.argv)[:200]}
    with contextlib.suppress(OSError):
        os.ftruncate(slot.fd, 0)
        os.pwrite(slot.fd, json.dumps(info).encode(), 0)
    return slot


def acquire(label="", lease_s=DEFAULT_LEASE_S):
    """Blocks until a slot is free and returns it. `label` is only for diagnostics; `lease_s` is the longest the
    holder intends to keep the slot (`coaltest --slots` reports a holder past it)."""
    if HELD_ENV in os.environ:
        return _Inherited()
    start = time.monotonic()
    n = slot_count()
    fds = []
    try:
        for i in range(n):
            fd = _open_slot(i)
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return _declare(Slot(fd, i, time.monotonic() - start), label, lease_s)
            except OSError as e:
                if e.errno not in (errno.EWOULDBLOCK, errno.EAGAIN):
                    raise
                fds.append(fd)
        fcntl.flock(fds[0], fcntl.LOCK_EX)       # every slot is busy: queue on slot 0
        return _declare(Slot(fds.pop(0), 0, time.monotonic() - start), label, lease_s)
    finally:
        for fd in fds:
            os.close(fd)


def held_env(slot):
    """Environment entries that tell a child process the tree already holds `slot`."""
    return {HELD_ENV: str(slot.index)}


def _flock_holders():
    """{inode: pid} of the processes holding a flock, from /proc/locks (this also finds `flock CMD` holders)."""
    out = {}
    try:
        with open("/proc/locks") as f:
            for line in f:
                w = line.split()
                if len(w) >= 6 and w[1] == "FLOCK" and "->" not in w:
                    out[int(w[5].split(":")[2])] = int(w[4])
    except (OSError, ValueError, IndexError):
        pass
    return out


def _proc_age(pid):
    """(seconds since the process started, command line) or (None, '')."""
    try:
        with open("/proc/%d/stat" % pid) as f:
            ticks = int(f.read().rsplit(")", 1)[1].split()[19])
        with open("/proc/uptime") as f:
            up = float(f.read().split()[0])
        with open("/proc/%d/cmdline" % pid, "rb") as f:
            cmd = f.read().replace(b"\0", b" ").decode("utf-8", "replace").strip()
        return up - ticks / os.sysconf("SC_CLK_TCK"), cmd[:120]
    except (OSError, ValueError, IndexError):
        return None, ""


def status():
    """[{index, busy, pid, held_s, lease_s, overdue, label, cmd}] for every slot, by trying to lock it.
    held_s is how long the holder has had the slot (declared start) or else how long its process has been running."""
    out = []
    holders = _flock_holders()
    for i in range(slot_count()):
        fd = _open_slot(i)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            out.append({"index": i, "busy": False})
        except OSError:
            info = {}
            with contextlib.suppress(OSError, ValueError):
                info = json.loads(os.pread(fd, 4096, 0).decode() or "{}")
            pid = holders.get(os.fstat(fd).st_ino) or info.get("pid")
            age, cmd = _proc_age(pid) if pid else (None, "")
            held = time.time() - info["start"] if info.get("pid") == pid and "start" in info else age
            lease = info.get("lease_s", DEFAULT_LEASE_S) if info.get("pid") == pid else DEFAULT_LEASE_S
            out.append({"index": i, "busy": True, "pid": pid, "held_s": held, "lease_s": lease,
                        "overdue": held is not None and held > lease, "label": info.get("label", ""), "cmd": cmd or info.get("cmd", "")})
        finally:
            os.close(fd)
    return out
