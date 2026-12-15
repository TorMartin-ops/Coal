#!/bin/sh
# The five-minute demo of docs/demo.md. From a clean clone:
#
#     tools/demo/demo.sh
#
# 1. builds the kernel and the user programs, 2. builds a guest root with the host's git and gcc on it,
# 3. records a session in a guest (git init and commit, a C compile and run), replays it, forks it, and replays the branches.
# Needs the build tools of README.md (CMake, NASM, GCC, grub-mkrescue, xorriso, mtools, dosfstools), QEMU, git, gcc and Python 3.9+.
# Writes only under build/ (and the test kit's image cache, ~/.cache/coal-testkit). Exit status 0 means every check passed.
set -eu
cd "$(dirname "$0")/../.."

for tool in cmake nasm grub-mkrescue qemu-system-x86_64 git gcc python3; do
    command -v "$tool" >/dev/null 2>&1 || { echo "demo: $tool is not installed (see README.md, Try it)" >&2; exit 2; }
done

start=$(date +%s)
echo "== 0. Build"
cmake -S src/CoalOS -B build/demo >/dev/null
cmake --build build/demo -j "$(nproc)" 2>&1 | tail -n 2

echo "== 0. Guest root: the host's bash, coreutils, git and gcc on an ext2 image"
python3 tools/demo/make_root.py build/demo build/demo-root

rm -rf build/demo-bundles
COAL_BUNDLE_DIR="$PWD/build/demo-bundles" python3 tools/demo/demo_session.py --build-dir build/demo-root
status=$?
echo "demo: total $(( $(date +%s) - start )) s (the build is included; a second run reuses it)"
exit $status
