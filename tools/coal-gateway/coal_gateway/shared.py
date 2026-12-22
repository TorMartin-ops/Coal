"""One loaded gateway that forks a process per sandbox ($COAL_GATEWAY_SHARED=1).

A gateway of its own costs about 9 MiB of private memory, nearly all of it Python with the same modules loaded. With this
switch the entry point starts (once per user) a server that has everything imported, hands it its stdin, stdout and stderr
over a unix socket, and becomes a small shell that waits. The server forks: the child is the gateway of that one sandbox
and shares the loaded pages copy-on-write.

What stays as it was: one process per sandbox (its own environment, working directory, QEMU, signals and crash), MCP on the
client's own pipes with nothing in between, the exit status, and that the VM ends with the client: the waiting shell holds a
connection to the child, and when that breaks the child shuts its VM down. QEMU is no longer a descendant of the process
the client started.

A child runs where the server runs, so the server must not serve a caller that is confined differently (another namespace,
cgroup, capability set, limit or security label): context() compares all of that on both sides. A caller that cannot be
served, for whatever reason, runs its gateway in its own process as without the switch.

This module is imported by the entry point before anything else: it may only import what is cheap.
"""
import fcntl
import os
import select
import signal
import socket
import struct
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
IMPORT_ENV = ("COAL_FS_WINDOW", "COAL_BUNDLE_MAX_MB", "COAL_TESTKIT_LEASE", "LANG", "LC_ALL", "LC_CTYPE")   # read when a module is imported
WAIT = 'read -r s; exit "${s:-1}"'              # the front after the hand-over: the child's exit status, 1 when it died
NAMESPACES = ("cgroup", "ipc", "mnt", "net", "pid", "time", "user", "uts")
STATUS = ("Uid", "Gid", "Groups", "CapInh", "CapPrm", "CapEff", "CapBnd", "CapAmb", "NoNewPrivs", "Seccomp", "Cpus_allowed",
          "Mems_allowed")


def wanted():
    return os.environ.get("COAL_GATEWAY_SHARED", "") not in ("", "0")


def idle_limit_s():
    """Seconds the server stays without a sandbox."""
    try:
        return float(os.environ.get("COAL_GATEWAY_SHARED_IDLE_S", "300"))
    except ValueError:
        return 300.0


def _read(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return ""


def context(pid="self"):
    """What confines a process. Two processes with equal contexts may do the same things to the host."""
    base = "/proc/%s/" % pid
    links = []
    for n in ["ns/" + n for n in NAMESPACES] + ["root"]:
        try:
            links.append(os.readlink(base + n))
        except OSError:
            links.append("?")
    status = [l for l in _read(base + "status").splitlines() if l.split(":")[0] in STATUS]
    if not status:
        raise OSError("cannot read what confines process %s" % pid)
    return "\n".join(links + status + [_read(base + "cgroup"), _read(base + "limits"), _read(base + "attr/current"), _read(base + "oom_score_adj")])


def key():
    """Names the server this process may use: the same code, interpreter, import-time settings and confinement."""
    import zlib                                  # not hashlib: it loads OpenSSL. The name is no secret, both ends check context().
    parts = [sys.executable, sys.version, context()]
    for d in (HERE, os.path.join(HERE, "..", "..", "testkit", "testkit")):
        try:
            for n in sorted(os.listdir(d)):
                if n.endswith(".py"):
                    st = os.stat(os.path.join(d, n))
                    parts.append("%s %d %d" % (os.path.join(d, n), st.st_mtime_ns, st.st_size))
        except OSError:
            pass
    parts += sorted("%s=%s" % kv for kv in os.environ.items() if kv[0].startswith("PYTHON") or kv[0] in IMPORT_ENV)
    data = "\0".join(parts).encode("utf-8", "surrogateescape")
    return "%08x%08x" % (zlib.crc32(data), zlib.adler32(data))


def directory():
    """The directory of the sockets: ours alone. Raises OSError when somebody else has made it or can write to it."""
    d = os.environ.get("COAL_GATEWAY_SHARED_DIR") or "/tmp/coal-gateway-%d" % os.getuid()
    try:
        os.mkdir(d, 0o700)
    except FileExistsError:
        pass
    st = os.lstat(d)
    if (st.st_mode & 0o170000) != 0o040000 or st.st_uid != os.getuid() or st.st_mode & 0o077:
        raise OSError("%s is not a private directory of this user" % d)
    return d


def _peer(s):
    """(pid, uid) of the process at the other end."""
    pid, uid, _ = struct.unpack("3i", s.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
    return pid, uid


# --- the entry point's side ---------------------------------------------------------------------------------------------
def _connect(path):
    s = socket.socket(socket.AF_UNIX)
    try:
        s.settimeout(10)
        s.connect(path)
        if _peer(s)[1] != os.getuid():
            raise OSError("the server behind %s belongs to another user" % path)
        return s
    except OSError:
        s.close()
        raise


def _start_server(path):
    """Starts the server for `path` unless another caller just did. It inherits the listening socket, so a connection made now waits
    in the queue until the server has loaded."""
    lock = os.open(path + ".lock", os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX)
        try:
            return _connect(path)
        except OSError:
            pass
        try:
            os.unlink(path)
        except OSError:
            pass
        with socket.socket(socket.AF_UNIX) as srv:
            srv.bind(path)
            srv.listen(128)
            os.set_inheritable(srv.fileno(), True)
            pid = os.fork()
            if pid == 0:
                try:
                    os.setsid()
                    if os.fork():                # not a child of the client's process, which would never reap it
                        os._exit(0)
                    os.chdir("/")
                    null = os.open(os.devnull, os.O_RDWR)
                    for fd in (0, 1, 2):
                        os.dup2(null, fd)
                    env = {k: v for k, v in os.environ.items() if k.startswith("PYTHON") or k in IMPORT_ENV or k in (
                        "PATH", "HOME", "LD_LIBRARY_PATH", "COAL_GATEWAY_SHARED_IDLE_S")}
                    os.closerange(3, srv.fileno())
                    os.closerange(srv.fileno() + 1, 1024)
                    os.execve(sys.executable, [sys.executable, os.path.join(HERE, "shared.py"), path, str(srv.fileno())], env)
                finally:
                    os._exit(127)
            os.waitpid(pid, 0)
        return _connect(path)
    finally:
        os.close(lock)


def front(argv):
    """Hands this process's standard streams, environment and arguments to a child of the server and waits for it as a shell.
    Returns (without having touched the streams) only when that is not possible."""
    s = None
    try:
        import json
        path = os.path.join(directory(), key() + ".sock")
        mask = os.umask(0)
        os.umask(mask)
        data = json.dumps({"argv": argv, "env": dict(os.environ), "cwd": os.getcwd(), "umask": mask}).encode()
        try:
            s = _connect(path)
        except OSError:
            s = _start_server(path)
        socket.send_fds(s, [struct.pack("I", len(data))], [0, 1, 2])
        s.sendall(data)
        if s.recv(1) != b"+":                   # from here on the streams are the child's
            raise OSError("the shared gateway turned this caller away")
    except (OSError, ValueError) as e:
        if s:
            s.close()
        print("coal-gateway: not using a shared gateway: %s" % e, file=sys.stderr, flush=True)
        return
    s.settimeout(None)
    os.dup2(s.fileno(), 0)
    null = os.open(os.devnull, os.O_WRONLY)
    os.dup2(null, 1)
    os.execve("/bin/sh", ["coal-mcp", "-c", WAIT], {})


# --- the server's side --------------------------------------------------------------------------------------------------
def _recv_exact(s, n):
    buf = b""
    while len(buf) < n:
        d = s.recv(n - len(buf))
        if not d:
            raise OSError("the caller went away")
        buf += d
    return buf


def _watch(conn):
    """The caller's process is gone: end this gateway as SIGTERM would, and by force when its VM does not end in time."""
    try:
        conn.recv(1)
    except OSError:
        pass
    os.kill(os.getpid(), signal.SIGTERM)
    time.sleep(10)
    os._exit(1)                                  # QEMU dies with the thread that started it


def _session(conn, main):
    """The forked child: becomes the gateway the caller asked for. Returns the exit status."""
    import json
    import threading
    os.setsid()
    signal.signal(signal.SIGCHLD, signal.SIG_DFL)
    head, fds, _, _ = socket.recv_fds(conn, 4, 3)
    head += _recv_exact(conn, 4 - len(head))
    if len(fds) != 3:
        raise OSError("expected three descriptors")
    req = json.loads(_recv_exact(conn, struct.unpack("I", head)[0]))
    for i, fd in enumerate(fds):
        os.dup2(fd, i)
        os.close(fd)
    os.environ.clear()
    os.environ.update(req["env"])
    os.umask(req["umask"])
    os.chdir(req["cwd"])
    sys.argv = ["coal-mcp"] + req["argv"]
    conn.settimeout(None)
    conn.sendall(b"+")
    threading.Thread(target=_watch, args=(conn,), daemon=True).start()
    try:
        main(req["argv"])
        return 0
    except SystemExit as e:
        if isinstance(e.code, str):
            print(e.code, file=sys.stderr)
        return e.code if isinstance(e.code, int) else 0 if e.code is None else 1


def serve(path, srv):
    """Forks a gateway for every caller with our own context, until there has been none for a while."""
    import gc
    sys.path.insert(0, os.path.dirname(HERE))
    from coal_gateway.cli import main_stdio
    mine, live, idle_since, limit = context(), set(), time.monotonic(), idle_limit_s()
    signal.signal(signal.SIGCHLD, lambda *_: None)
    wake_r, wake_w = os.pipe()                   # a child that ends interrupts the wait below
    os.set_blocking(wake_w, False)
    os.set_blocking(wake_r, False)
    signal.set_wakeup_fd(wake_w, warn_on_full_buffer=False)
    gc.collect()
    gc.freeze()                                  # the collector leaves the loaded objects, and so their shared pages, alone
    while True:
        ready = select.select([srv, wake_r], [], [], None if live else max(0.0, idle_since + limit - time.monotonic()))[0]
        if wake_r in ready:
            os.read(wake_r, 4096)
        while live:
            pid, _ = os.waitpid(-1, os.WNOHANG)
            if not pid:
                break
            live.discard(pid)
            idle_since = time.monotonic()
        if srv in ready:
            conn, _ = srv.accept()
            conn.settimeout(10)
            pid, uid = _peer(conn)
            try:
                same = uid == os.getuid() and context(pid) == mine
            except OSError:
                same = False
            if same:
                child = os.fork()
                if child == 0:
                    status = 1
                    try:
                        signal.set_wakeup_fd(-1)
                        srv.close()
                        os.close(wake_r)
                        os.close(wake_w)
                        status = _session(conn, main_stdio)
                    except BaseException:        # noqa: BLE001 - whatever happens, this process must not go on as a second server
                        import traceback
                        traceback.print_exc()
                    try:
                        sys.stdout.flush()
                        conn.sendall(b"%d\n" % status)
                    except (OSError, ValueError):
                        pass
                    os._exit(status)
                live.add(child)
            conn.close()
        elif not live and time.monotonic() - idle_since >= limit:
            lock = os.open(path + ".lock", os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
            fcntl.flock(lock, fcntl.LOCK_EX)     # nobody starts another server for this path meanwhile
            if not select.select([srv], [], [], 0)[0]:
                os.unlink(path)
                return
            os.close(lock)


if __name__ == "__main__":
    serve(sys.argv[1], socket.socket(fileno=int(sys.argv[2])))
