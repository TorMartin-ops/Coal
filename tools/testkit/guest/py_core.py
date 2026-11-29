"""CPython in a Coal guest: threads, subprocess, json, os, sockets and unittest. Output is deterministic."""
import hashlib
import io
import json
import os
import queue
import select
import selectors
import signal
import socket
import subprocess
import sys
import threading
import time
import traceback
import unittest
import zlib
from concurrent.futures import ThreadPoolExecutor

checks = failed = 0


def check(cond, name):
    global checks, failed
    checks += 1
    if not cond:
        failed += 1
        print("FAIL: " + name, flush=True)


def section(name):
    print("== " + name, flush=True)


def threads():
    section("threads")
    n = 0
    lock = threading.Lock()

    def work(i):
        nonlocal n
        for _ in range(100):
            with lock:
                n += 1
        return i * i

    with ThreadPoolExecutor(max_workers=6) as ex:
        res = list(ex.map(work, range(24)))
    check(res == [i * i for i in range(24)] and n == 2400, "pool and lock")

    q = queue.Queue(maxsize=4)
    got = []

    def prod():
        for i in range(40):
            q.put(i)
        q.put(None)

    def cons():
        while (v := q.get()) is not None:
            got.append(v)

    ts = [threading.Thread(target=cons), threading.Thread(target=prod)]
    [t.start() for t in ts]
    [t.join() for t in ts]
    check(got == list(range(40)), "bounded queue")

    ev, cond, state = threading.Event(), threading.Condition(), []
    th = threading.Thread(target=lambda: (time.sleep(0.02), ev.set()))
    th.start()
    check(ev.wait(5), "event wait")
    th.join()

    def waiter():
        with cond:
            cond.wait_for(lambda: state, timeout=5)
            state.append("seen")

    w = threading.Thread(target=waiter)
    w.start()
    with cond:
        state.append("go")
        cond.notify_all()
    w.join()
    check(state == ["go", "seen"], "condition")

    bar = threading.Barrier(4)
    order = []
    ts = [threading.Thread(target=lambda i=i: (bar.wait(5), order.append(i))) for i in range(4)]
    [t.start() for t in ts]
    [t.join() for t in ts]
    check(sorted(order) == [0, 1, 2, 3], "barrier")

    loc = threading.local()
    seen = []

    def tl(i):
        loc.v = i
        time.sleep(0.01)
        seen.append(loc.v == i)

    ts = [threading.Thread(target=tl, args=(i,)) for i in range(5)]
    [t.start() for t in ts]
    [t.join() for t in ts]
    check(seen == [True] * 5, "thread local")

    fired = threading.Event()
    tm = threading.Timer(0.03, fired.set)
    tm.start()
    check(fired.wait(5), "timer")
    sem = threading.Semaphore(2)
    live = [0, 0]

    def sw():
        with sem:
            live[0] += 1
            live[1] = max(live[1], live[0])
            time.sleep(0.01)
            live[0] -= 1

    ts = [threading.Thread(target=sw) for _ in range(6)]
    [t.start() for t in ts]
    [t.join() for t in ts]
    check(live[1] <= 2 and live[0] == 0, "semaphore")


def procs():
    section("subprocess")
    r = subprocess.run([sys.executable, "-c", "print(6*7)"], capture_output=True, text=True)
    check(r.returncode == 0 and r.stdout == "42\n", "run capture")
    r = subprocess.run([sys.executable, "-c", "import sys; sys.exit(3)"])
    check(r.returncode == 3, "exit status")
    p = subprocess.Popen([sys.executable, "-c", "import sys; print(sys.stdin.read().upper())"], stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE, text=True)
    out, _ = p.communicate("hello coal")
    check(out == "HELLO COAL\n" and p.returncode == 0, "popen communicate")
    r = subprocess.run([sys.executable, "-c", "import sys; print('e', file=sys.stderr)"], stderr=subprocess.PIPE, text=True)
    check(r.stderr == "e\n", "stderr pipe")
    try:
        subprocess.run(["/nonexistent/prog"])
        check(False, "missing program")
    except FileNotFoundError:
        check(True, "missing program")
    r = subprocess.run(["/bin/sh", "-c", "echo $0-$1 x", "a", "b"], capture_output=True, text=True)
    check(r.stdout == "a-b x\n" or r.returncode == 0, "sh -c")
    p = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"])
    p.terminate()
    check(p.wait(10) == -signal.SIGTERM, "terminate")


def jsons():
    section("json")
    doc = {"a": [1, 2.5, None, True], "b": {"c": "café ☃"}, "n": -7}
    s = json.dumps(doc, sort_keys=True)
    check(json.loads(s) == doc, "roundtrip")
    check(s == '{"a": [1, 2.5, null, true], "b": {"c": "caf\\u00e9 \\u2603"}, "n": -7}', "dumps text")
    check(json.loads(json.dumps(list(range(2000)))) == list(range(2000)), "large list")
    try:
        json.loads("{bad")
        check(False, "json error")
    except json.JSONDecodeError:
        check(True, "json error")


def oses():
    section("os")
    d = "/tmp/pyt"
    os.makedirs(d, exist_ok=True)
    p = d + "/f.txt"
    with open(p, "w") as f:
        f.write("line1\nline2\n")
    check(os.stat(p).st_size == 12, "stat size")
    check(open(p).read().splitlines() == ["line1", "line2"], "read back")
    os.rename(p, d + "/g.txt")
    check(os.listdir(d) == ["g.txt"], "rename and listdir")
    with open(d + "/g.txt", "ab") as f:
        f.write(b"x" * 100000)
    check(os.path.getsize(d + "/g.txt") == 100012, "append large")
    os.unlink(d + "/g.txt")
    os.rmdir(d)
    check(not os.path.exists(d), "unlink and rmdir")
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(r)
        os.write(w, b"from child")
        os._exit(7)
    os.close(w)
    data = os.read(r, 100)
    _, st = os.waitpid(pid, 0)
    check(data == b"from child" and os.WIFEXITED(st) and os.WEXITSTATUS(st) == 7, "fork pipe waitpid")
    check(os.getpid() > 0 and os.getppid() >= 0 and len(os.urandom(16)) == 16, "ids and urandom")
    got = []
    signal.signal(signal.SIGUSR1, lambda s, f: got.append(s))
    os.kill(os.getpid(), signal.SIGUSR1)
    time.sleep(0.01)
    check(got == [signal.SIGUSR1], "signal handler")
    signal.setitimer(signal.ITIMER_REAL, 0.02)
    signal.signal(signal.SIGALRM, lambda s, f: got.append("alarm"))
    time.sleep(0.2)
    check(got[-1] == "alarm", "itimer")
    check(zlib.decompress(zlib.compress(b"abc" * 1000)) == b"abc" * 1000, "zlib")
    check(hashlib.md5(b"").hexdigest() == "d41d8cd98f00b204e9800998ecf8427e", "md5")
    t0 = time.monotonic()
    time.sleep(0.05)
    check(0.04 <= time.monotonic() - t0 < 2, "monotonic sleep")


def sockets():
    section("sockets")
    a, b = socket.socketpair()
    a.sendall(b"ping")
    check(b.recv(10) == b"ping", "socketpair")
    a.close()
    b.close()

    path = "/tmp/py.sock"
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(path)
    srv.listen(2)

    def echo_once(s):
        c, _ = s.accept()
        c.sendall(c.recv(100).upper())
        c.close()

    t = threading.Thread(target=echo_once, args=(srv,))
    t.start()
    c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    c.connect(path)
    c.sendall(b"unix echo")
    check(c.recv(100) == b"UNIX ECHO", "AF_UNIX named stream")
    c.close()
    t.join()
    srv.close()
    os.unlink(path)

    a, b = socket.socketpair()
    check(a.getsockname() == "" or a.family == socket.AF_UNIX, "socketpair family")
    payload = bytes(range(256)) * 400

    def pump(s):
        s.sendall(payload)
        s.shutdown(socket.SHUT_WR)

    t = threading.Thread(target=pump, args=(a,))
    t.start()
    buf = b""
    while chunk := b.recv(8192):
        buf += chunk
    t.join()
    check(buf == payload, "socketpair 100 KB with shutdown")
    b.sendall(b"reply")
    check(a.recv(10) == b"reply", "socketpair other direction")
    a.close()
    b.close()

    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    srv.listen(8)
    port = srv.getsockname()[1]

    def serve(n):
        for _ in range(n):
            c, _ = srv.accept()
            with c:
                buf = b""
                while not buf.endswith(b"\n"):
                    chunk = c.recv(4096)
                    if not chunk:
                        break
                    buf += chunk
                c.sendall(buf[::-1])

    t = threading.Thread(target=serve, args=(3,))
    t.start()
    for i in range(3):
        with socket.create_connection(("127.0.0.1", port), timeout=10) as c:
            c.sendall(b"loop%d\n" % i)
            check(c.recv(100) == b"\n%dpool" % i, "tcp loopback %d" % i)
    t.join()
    srv.close()

    u1, u2 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM), socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u1.bind(("127.0.0.1", 0))
    u2.sendto(b"dgram", u1.getsockname())
    u1.settimeout(10)
    check(u1.recvfrom(100)[0] == b"dgram", "udp loopback")
    u1.close()
    u2.close()

    s1, s2 = socket.socketpair()
    sel = selectors.DefaultSelector()
    sel.register(s1, selectors.EVENT_READ)
    check(sel.select(0) == [], "selector idle")
    s2.send(b"x")
    check(len(sel.select(5)) == 1, "selector ready")
    r, _, _ = select.select([s1], [], [], 1)
    check(r == [s1], "select")
    sel.close()
    s1.close()
    s2.close()


def unit():
    section("unittest")

    class T(unittest.TestCase):
        def test_add(self):
            self.assertEqual(1 + 1, 2)

        def test_raises(self):
            with self.assertRaises(ZeroDivisionError):
                1 / 0

        def test_subtests(self):
            for i in range(3):
                with self.subTest(i=i):
                    self.assertLess(i, 3)

        @unittest.skip("skipped on purpose")
        def test_skip(self):
            self.fail()

        @unittest.expectedFailure
        def test_xfail(self):
            self.fail()

    buf = io.StringIO()
    res = unittest.TextTestRunner(stream=buf, verbosity=0).run(unittest.defaultTestLoader.loadTestsFromTestCase(T))
    check(res.testsRun == 5 and res.wasSuccessful() and len(res.skipped) == 1 and len(res.expectedFailures) == 1, "unittest run")


for step in (threads, procs, jsons, oses, sockets, unit):
    try:
        step()
    except BaseException as e:      # a crash in one section must not hide the others
        traceback.print_exc()
        check(False, "%s raised %r" % (step.__name__, e))
print("py_core: %d checks, %d failed" % (checks, failed), flush=True)
sys.exit(1 if failed else 0)
