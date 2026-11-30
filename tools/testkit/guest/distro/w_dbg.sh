export PATH=/usr/bin:/bin LC_ALL=C PYTHONDONTWRITEBYTECODE=1
cat > /tmp/d.py <<'PYEOF'
import faulthandler, sys, os
faulthandler.dump_traceback_later(40, exit=False)
print("@@BEGIN", flush=True)
import threading, queue
q = queue.Queue(); res = []
def worker():
    while True:
        item = q.get()
        if item is None: break
        res.append(item * item)
ts = [threading.Thread(target=worker) for _ in range(4)]
for t in ts: t.start()
for i in range(100): q.put(i)
for _ in ts: q.put(None)
for t in ts: t.join()
print(len(res), flush=True)
import multiprocessing as mp
def sq(x): return x * x
ctx = mp.get_context("fork")
for l in open("/proc/self/maps"):
    if "python3.12 " in l or "libc.so" in l: print(l.rstrip(), flush=True)
with ctx.Pool(3) as pool:
    print(pool.map(sq, range(20)), flush=True)
print("@@END 1")
PYEOF
/usr/bin/python3.12 -I -B /tmp/d.py 2>&1
echo "rc=$?"
