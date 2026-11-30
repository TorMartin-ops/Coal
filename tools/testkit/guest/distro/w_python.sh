# Workload (e): the distribution's python3.12 (glibc, dynamic extension modules): unittest, sqlite3, subprocess, multiprocessing,
# threading, json, hashlib, zlib, socket, ctypes. The script prints only values that do not vary.
export PATH=/usr/bin:/bin LC_ALL=C TZ=UTC PYTHONHASHSEED=0 PYTHONDONTWRITEBYTECODE=1
W=${1:-/tmp/w}
mkdir -p "$W" && cd "$W" || exit 1
exec 2>&1 </dev/null
cat > "$W/w.py" <<'PYEOF'
import sys, os, json, hashlib, zlib, struct, math, re, io, collections, itertools, functools, textwrap, base64, binascii

print("@@BEGIN")
n = 0
def section(name):
    global n
    n += 1
    print("==", name)

section("basics")
print(sys.version_info[:2], sys.platform, sys.byteorder, sys.maxsize)
print(sorted(collections.Counter("mississippi").items()))
print(list(itertools.islice(itertools.permutations("abcd"), 5)))
print(functools.reduce(lambda a, b: a * b, range(1, 21)))
print(json.dumps({"b": [1, 2.5, None, True], "a": {"x": "é"}}, sort_keys=True))
print(hashlib.sha256(b"coal").hexdigest()[:16], hashlib.md5(b"coal").hexdigest()[:16], hashlib.sha1(b"coal").hexdigest()[:16])
print(zlib.crc32(b"hello world"), len(zlib.compress(b"a" * 10000, 9)), zlib.decompress(zlib.compress(b"xyz")))
print(struct.pack("<IHb", 1, 2, 3).hex(), math.floor(math.sqrt(2) * 1e6), round(math.pi, 5))
print(re.findall(r"(\w+)@(\w+)\.org", "ann@example.org, bob@test.org"))
print(base64.b64encode(b"\x00\xffhello").decode(), binascii.hexlify(b"ab").decode())
print(textwrap.fill("the quick brown fox jumps over the lazy dog " * 2, 30))

section("files and os")
os.makedirs("d/sub", exist_ok=True)
for i in range(5):
    with open("d/sub/f%d.txt" % i, "w") as f:
        f.write("line\n" * (i + 1))
print(sorted(os.listdir("d/sub")), [os.stat("d/sub/f%d.txt" % i).st_size for i in range(5)])
print(sum(len(fs) for _, _, fs in os.walk("d")))
os.rename("d/sub/f0.txt", "d/sub/g0.txt")
os.symlink("g0.txt", "d/link") if hasattr(os, "symlink") else None
print(os.path.exists("d/sub/g0.txt"), os.path.getsize("d/sub/g0.txt"))
import tempfile, shutil, glob
with tempfile.TemporaryDirectory() as t:
    shutil.copytree("d", os.path.join(t, "copy"), symlinks=True)
    print(len(glob.glob(os.path.join(t, "copy", "sub", "*.txt"))))
fd = os.open("d/bin", os.O_CREAT | os.O_RDWR, 0o644)
os.write(fd, bytes(range(256)) * 16)
os.lseek(fd, 100, 0)
print(os.read(fd, 4).hex(), os.fstat(fd).st_size)
os.ftruncate(fd, 10)
print(os.fstat(fd).st_size)
os.close(fd)
import mmap
with open("d/bin", "r+b") as f, mmap.mmap(f.fileno(), 0) as m:
    m[0:2] = b"ZZ"
    print(m[:4], len(m))
print(open("d/bin", "rb").read(3))

section("sqlite3")
import sqlite3
db = sqlite3.connect("test.db")
db.execute("create table t (id integer primary key, name text, score real)")
db.executemany("insert into t (name, score) values (?, ?)", [("n%02d" % i, i * 1.5) for i in range(200)])
db.commit()
print(db.execute("select count(*), sum(score), min(name), max(name) from t").fetchone())
print(db.execute("select name from t where score between 10 and 14 order by score desc").fetchall())
db.execute("create index ix on t(name)")
print(db.execute("select count(*) from t where name like 'n1%'").fetchone())
db.execute("update t set score = score * 2 where id % 2 = 0")
print(db.execute("select round(sum(score), 1) from t").fetchone())
db.execute("create virtual table ft using fts5(body)") if False else None
cur = db.cursor()
cur.executescript("begin; insert into t (name, score) values ('x', 1); rollback;")
print(db.execute("select count(*) from t").fetchone(), db.execute("pragma integrity_check").fetchone())
db.close()
m2 = sqlite3.connect(":memory:")
m2.create_function("sq", 1, lambda x: x * x)
print(m2.execute("select sq(12)").fetchone(), sqlite3.sqlite_version_info >= (3, 30))

section("subprocess")
import subprocess
print(subprocess.run(["echo", "hello"], capture_output=True, text=True).stdout.strip())
p = subprocess.run("echo out; echo err >&2; exit 3", shell=True, capture_output=True, text=True)
print(p.returncode, p.stdout.strip(), p.stderr.strip())
print(subprocess.check_output(["sh", "-c", "cat | tr a-z A-Z"], input=b"piped data").decode())
pr = subprocess.Popen(["sort"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
out, _ = pr.communicate(b"c\nb\na\n")
print(out.split(), pr.returncode)
try:
    subprocess.run(["/nonexistent"], check=True)
except FileNotFoundError as e:
    print("FileNotFoundError", e.errno)
p1 = subprocess.Popen(["printf", "x\\ny\\nz\\n"], stdout=subprocess.PIPE)
p2 = subprocess.Popen(["wc", "-l"], stdin=p1.stdout, stdout=subprocess.PIPE)
p1.stdout.close()
print(p2.communicate()[0].strip().decode())
print(subprocess.run([sys.executable, "-I", "-c", "import sys; print(sys.argv[1:], 6*7)", "a", "b"], capture_output=True, text=True).stdout.strip())
r = subprocess.run(["sleep", "5"], timeout=0.3) if False else None
try:
    subprocess.run(["sleep", "5"], timeout=0.3)
except subprocess.TimeoutExpired:
    print("timeout")

section("threading")
import threading, queue
q = queue.Queue()
res = []
def worker():
    while True:
        item = q.get()
        if item is None:
            break
        res.append(item * item)
ts = [threading.Thread(target=worker) for _ in range(4)]
for t in ts: t.start()
for i in range(100): q.put(i)
for _ in ts: q.put(None)
for t in ts: t.join()
print(len(res), sum(res))
lock = threading.Lock(); cnt = [0]
def inc():
    for _ in range(2000):
        with lock: cnt[0] += 1
ts = [threading.Thread(target=inc) for _ in range(4)]
for t in ts: t.start()
for t in ts: t.join()
print(cnt[0])
ev = threading.Event(); out = []
t = threading.Thread(target=lambda: (ev.wait(), out.append("woken")))
t.start(); ev.set(); t.join(); print(out)

section("multiprocessing")
import multiprocessing as mp

def sq(x): return x * x
if True:
    ctx = mp.get_context("fork")
    with ctx.Pool(3) as pool:
        print(pool.map(sq, range(20)))
    pq = ctx.Queue()
    ps = [ctx.Process(target=lambda i=i: pq.put(i * 10)) for i in range(3)]
    for p in ps: p.start()
    got = sorted(pq.get() for _ in ps)
    for p in ps: p.join()
    print(got, [p.exitcode for p in ps])
    v = ctx.Value("i", 0)
    def bump():
        for _ in range(100):
            with v.get_lock(): v.value += 1
    ps = [ctx.Process(target=bump) for _ in range(3)]
    for p in ps: p.start()
    for p in ps: p.join()
    print(v.value)
    a, b = ctx.Pipe()
    pp = ctx.Process(target=lambda: b.send({"k": [1, 2, 3]}))
    pp.start(); print(a.recv()); pp.join()
    shm = ctx.Array("d", [0.0] * 4)
    def fill():
        for i in range(4): shm[i] = i * 0.5
    pp = ctx.Process(target=fill); pp.start(); pp.join(); print(list(shm))
open("spawn_t.py", "w").write("import multiprocessing as mp\nif __name__ == '__main__':\n    with mp.get_context('spawn').Pool(2) as pool:\n        print(pool.map(abs, [-1, -2, -3]))\n")
print(subprocess.run([sys.executable, "-I", "-B", "spawn_t.py"], capture_output=True, text=True).stdout.strip())

section("sockets")
import socket
a, b = socket.socketpair()
a.sendall(b"ping"); print(b.recv(10)); a.close(); b.close()
srv = socket.socket(); srv.bind(("127.0.0.1", 0)); srv.listen(1)
port = srv.getsockname()[1]
def serve():
    c, _ = srv.accept(); c.sendall(c.recv(100).upper()); c.close()
t = threading.Thread(target=serve); t.start()
c = socket.create_connection(("127.0.0.1", port)); c.sendall(b"echo me"); print(c.recv(100)); c.close(); t.join(); srv.close()
import select
r, w, x = select.select([], [], [], 0.01); print(r, w, x)

section("unittest")
import unittest
class T(unittest.TestCase):
    def test_a(self): self.assertEqual(sum(range(10)), 45)
    def test_b(self): self.assertRaises(ZeroDivisionError, lambda: 1 / 0)
    def test_c(self): self.assertIn("x", "xyz")
    @unittest.skip("skipped")
    def test_d(self): self.fail()
    def test_e(self):
        with self.subTest(i=1): self.assertTrue(True)
class U(unittest.TestCase):
    def setUp(self): self.d = {"k": 1}
    def test_f(self): self.assertEqual(self.d["k"], 1)
    def test_g(self): self.assertAlmostEqual(0.1 + 0.2, 0.3)
s = io.StringIO()
res = unittest.TextTestRunner(stream=s, verbosity=0).run(unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__]))
print(res.testsRun, len(res.failures), len(res.errors), len(res.skipped), res.wasSuccessful())

section("ctypes and misc")
import ctypes, ctypes.util
libc = ctypes.CDLL(None)
print(libc.abs(-5), libc.strlen(b"coal"))
import datetime, time, random, decimal, fractions, statistics, pickle, copy, gc, heapq, bisect
print(datetime.datetime(2020, 2, 29, 12, 0).strftime("%Y-%m-%d %H:%M %j %a"), datetime.timedelta(days=100).total_seconds())
random.seed(42); print(random.randint(1, 1000), random.random())
print(decimal.Decimal("1.1") + decimal.Decimal("2.2"), fractions.Fraction(3, 12), statistics.mean([1, 2, 3, 4]))
print(pickle.loads(pickle.dumps({"a": [1, (2, 3)]})))
h = []; [heapq.heappush(h, x) for x in (5, 1, 4)]; print([heapq.heappop(h) for _ in range(3)], bisect.bisect([1, 3, 5], 4))
t0 = time.monotonic(); time.sleep(0.05); print(0.04 < time.monotonic() - t0 < 1.0)
import signal
got = []
signal.signal(signal.SIGUSR1, lambda s, f: got.append(s)); os.kill(os.getpid(), signal.SIGUSR1); print(got)
print("@@END", n)
PYEOF
/usr/bin/python3.12 -I -B "$W/w.py" > /tmp/py.log 2>&1 &
pid=$!
i=0
while kill -0 $pid 2>/dev/null && [ $i -lt 400 ]; do sleep 1; i=$((i + 1)); done
hung=0
if kill -0 $pid 2>/dev/null; then hung=1; kill -9 $pid; fi
wait $pid 2>/dev/null
cat /tmp/py.log | head -150 | cut -c1-160
[ $hung = 1 ] && echo HUNG
echo "@@END 0"
exit 0
