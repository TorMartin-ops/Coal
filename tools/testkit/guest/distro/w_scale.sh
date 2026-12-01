# Scaling measurement (not a workload): the same jobs with 1 to N parallel workers, wall time of each. For `coaltest --smp N` and
# tools/bench/smp_scaling.sh. Prints MEAS lines and the big kernel lock statistics (/proc/bklstat) of the whole run.
export PATH=/usr/bin:/bin LC_ALL=C TZ=UTC PYTHONHASHSEED=0 PYTHONDONTWRITEBYTECODE=1
W=${1:-/tmp/w}
mkdir -p "$W" && cd "$W" || exit 1
exec 2>&1 </dev/null
up() { read a b < /proc/uptime; echo ${a%.*}${a#*.}; }       # centiseconds
N=0
while read k rest; do [ "$k" = processor ] && N=$((N + 1)); done < /proc/cpuinfo
echo "MEAS cpus $N"

# make -jJ over 16 C files (compile only)
i=0
while [ $i -lt 16 ]; do
    echo "int f$i(int x) { int s = 0; for (int k = 0; k < x; k++) s += (k * $i) ^ (s >> 3); return s; }" > c$i.c
    i=$((i + 1))
done
{ printf 'OBJS ='; i=0; while [ $i -lt 16 ]; do printf ' c%d.o' $i; i=$((i + 1)); done; printf '\nall: $(OBJS)\n%%.o: %%.c\n\tgcc -O2 -c -o $@ $<\nclean:\n\trm -f *.o\n'; } > Makefile
for J in 1 2 4; do
    [ $J -gt $N ] && [ $J -gt 1 ] && continue
    make clean >/dev/null; t0=$(up); make -j$J >/dev/null; t1=$(up)
    echo "MEAS make_j${J}_ms $(( (t1 - t0) * 10 ))"
done

# parallel python: J processes, each the same pure-Python loop
for J in 1 2 4; do
    [ $J -gt $N ] && [ $J -gt 1 ] && continue
    t0=$(up); k=0
    while [ $k -lt $J ]; do python3.12 -c "s=0
for i in range(600000): s+=i*i%7" & k=$((k + 1)); done
    wait; t1=$(up)
    echo "MEAS python_x${J}_ms $(( (t1 - t0) * 10 ))"
done
while read k v; do echo "MEAS bkl_$k $v"; done < /proc/bklstat
echo "@@END 0"
