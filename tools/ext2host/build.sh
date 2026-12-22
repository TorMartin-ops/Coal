#!/bin/sh
# Builds the ext2 user-space harness: the driver and VFS sources compiled for the host with ASAN/UBSAN.
# usage: build.sh OUTDIR
set -e
here=$(cd "$(dirname "$0")" && pwd)
S=$here/../../src/CoalOS
out=${1:?outdir}
mkdir -p "$out"
KF="-m64 -O1 -g -ffreestanding -nostdinc -fno-builtin -mgeneral-regs-only -fno-stack-protector -fsanitize=address,undefined -fno-sanitize-recover=undefined -I$S/include -I$S/kernel -w"
objs=
for f in $(ls $S/kernel/fs/ext2/*.c | grep -v ext2_debug.c) $S/kernel/fs/vfs/vfs.c $S/kernel/fs/vfs/namei.c $S/kernel/fs/vfs/dcache.c $S/kernel/fs/vfs/page_cache.c $S/kernel/fs/vfs/flock.c $S/kernel/memory/reclaim.c $here/harness.c; do
    o=$out/$(basename "$f").o
    gcc -c $KF "$f" -o "$o" &
    objs="$objs $o"
done
wait
gcc -c -O1 -g -fsanitize=address,undefined -w "$here/shim_host.c" -o "$out/shim_host.o"
gcc -c -O1 -g -fsanitize=address,undefined -w "$here/fuzz.c" -o "$out/fuzz.o"
gcc -c -O1 -g -fsanitize=address,undefined -w "$here/crash.c" -o "$out/crash.o"
gcc -fsanitize=address,undefined $objs "$out/shim_host.o" "$out/fuzz.o" -o "$out/ext2fuzz"
gcc -fsanitize=address,undefined $objs "$out/shim_host.o" "$out/crash.o" -o "$out/ext2crash"
gcc -c -O1 -g -fsanitize=address,undefined -w "$here/xattr_probe.c" -o "$out/xattr_probe.o"
gcc -fsanitize=address,undefined $objs "$out/shim_host.o" "$out/xattr_probe.o" -o "$out/ext2xattr"
gcc -c -O1 -g -fsanitize=address,undefined -w "$here/enospc.c" -o "$out/enospc.o"
gcc -fsanitize=address,undefined $objs "$out/shim_host.o" "$out/enospc.o" -o "$out/ext2enospc"
