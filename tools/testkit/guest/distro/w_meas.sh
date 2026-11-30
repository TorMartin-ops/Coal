# Measurement only (not a workload): python3 start-up time and the memory ten python processes hold.
export PATH=/usr/bin:/bin LC_ALL=C TZ=UTC PYTHONHASHSEED=0 PYTHONDONTWRITEBYTECODE=1
exec 2>&1 </dev/null
up() { read a b < /proc/uptime; echo ${a%.*}${a#*.}; }
free() { while read k v u; do [ "$k" = MemFree: ] && echo $v; done < /proc/meminfo; }
python3.12 -c pass
t0=$(up)
for i in 1 2 3 4 5; do python3.12 -c pass; done
t1=$(up)
echo "MEAS python_startup_ms $(( (t1 - t0) * 10 / 5 ))"
f0=$(free)
for i in 1 2 3 4 5 6 7 8 9 10; do python3.12 -c "import time, json, re, os; time.sleep(60)" & done
sleep 15
f1=$(free)
echo "MEAS ten_python_kB $(( f0 - f1 ))"
kill $(jobs -p) 2>/dev/null
echo "@@END 0"
