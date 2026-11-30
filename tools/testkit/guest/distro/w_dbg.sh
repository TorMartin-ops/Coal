export PATH=/usr/bin:/bin LC_ALL=C PYTHONDONTWRITEBYTECODE=1
cat > /tmp/d.py <<'PYEOF'
import faulthandler, sys, os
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
with ctx.Pool(3) as pool:
    print(pool.map(sq, range(20)), flush=True)

PYEOF
/usr/bin/python3.12 -I -B /tmp/d.py 2>&1 &
pid=$!
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30; do
  kill -0 $pid 2>/dev/null || break
  sleep 1
done
if kill -0 $pid 2>/dev/null; then
  echo HUNG
  cat /proc/stalldump
  kill -9 $pid
fi
wait $pid
echo "rc=$?"
echo "@@END 1"
