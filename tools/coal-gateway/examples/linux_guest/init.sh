#!/bin/sh
# PID 1 of a Linux guest for verdicts (docs/agent-vm/verdict.md): runs /coal-verdict.sh, prints its result line and powers off.
# The image needs sh, date (with %N), cat, rm and busybox; the kernel needs devtmpfs, proc and an 8250 console.
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin
busybox mkdir -p /proc /sys /dev /tmp
busybox mount -t proc proc /proc
busybox mount -t sysfs sys /sys
busybox mount -t devtmpfs dev /dev
busybox mkdir -p /dev/shm
busybox mount -t tmpfs tmp /tmp
busybox ip link set lo up
exec </dev/null >/dev/ttyS0 2>&1

key=$(cat /coal-key)
rm /coal-key /coal-init
limit=600
for word in $(cat /proc/cmdline); do
    case $word in coal.budget=*) limit=${word#coal.budget=} ;; esac
done

start=$(date +%s%N)
busybox timeout -s KILL "$limit" /bin/sh /coal-verdict.sh
code=$?
ns=$(($(date +%s%N) - start))
timeout=0
[ "$ns" -ge "${limit}000000000" ] && timeout=1 && code=-1
printf '\n@@COALTEST exit=%d signal=0 timeout=%d ns=%d key=%s\n' "$code" "$timeout" "$ns" "$key"
sleep 1
busybox poweroff -f
