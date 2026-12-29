#!/bin/sh
# built_with.sh CC NASM LD OUT: one line with the versions of the tools whose output ends up in the kernel and the disk image.
set -eu
PATH="$PATH:/usr/sbin:/sbin"
version() { sed -n '1s/^[^.]*[^0-9.]\([0-9][0-9]*\.[0-9.]*\).*/\1/p'; }
gcc=$("$1" -dumpfullversion -dumpversion)
nasm=$("$2" -v | version)
ld=$("$3" --version | sed -n '1s/.* //p')
mke2fs=$(mke2fs -V 2>&1 | version) || mke2fs=
printf 'cc %s, nasm %s, ld %s, mke2fs %s\n' "${gcc:-?}" "${nasm:-?}" "${ld:-?}" "${mke2fs:-?}" >"$4.part"
mv "$4.part" "$4"
