#!/bin/sh
# SMP scaling: make -jJ over 16 C files, J parallel python processes and the big kernel lock statistics, with 1, 2, 4 ... guest CPUs.
#
#   tools/bench/smp_scaling.sh [--kvm] [CPU counts...]        default counts: 1 2 4, --kvm uses the host's KVM (WSL2: /dev/kvm)
#
# One line per run: MEAS name value. Guest wall time (MTTCG without --kvm) needs a free host core per guest CPU: with fewer host
# cores than guest CPUs the numbers say nothing about scaling. bkl_held_tsc / bkl_wall_tsc is the share of time the lock is held
# (it can not exceed 1 and is the ceiling of the speed-up while all kernel work needs the lock); bkl_wait_tsc is the time CPUs
# spent waiting for it, summed over CPUs. Results go to build/smp-scaling/<n>cpu.log.
set -e
cd "$(dirname "$0")/../.."
ACCEL=
[ "$1" = "--kvm" ] && { ACCEL="--accel kvm"; shift; }
COUNTS=${*:-1 2 4}
mkdir -p build/smp-scaling
echo "host cores: $(nproc)"
for n in $COUNTS; do
    out=build/smp-scaling/${n}cpu
    ./tools/testkit/coaltest --no-record $ACCEL --smp "$n" --tag long --out "$out" distro/scale > "$out.log" 2>&1 || true
    echo "== $n guest CPUs"
    grep -h "MEAS" "$out.log" "$out"/*/output*.log 2>/dev/null | sort -u
done
