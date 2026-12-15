#!/usr/bin/env python3
"""Where the guest's instructions go.

    profile.py BUILD_DIR OUT PROGRAM [ARG...]

Boots one guest the way the test kit does (icount, one CPU) with the per-translation-block counting plugin
(build it with build.sh) and runs PROGRAM in init's test mode; OUT gets "pc executions instructions" per block.
Prints the kernel functions by instructions executed. An existing OUT is only reported again (RERUN=1 reruns).
"[user]" is everything below the kernel's half: firmware, early boot and user programs. TOP=N rows (default 40).
"""
import sys, os, subprocess, tempfile, bisect, collections
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "testkit"))
from testkit import qemu
b, out, argv = sys.argv[1], sys.argv[2], sys.argv[3:]
if not os.path.exists(out) or os.environ.get("RERUN"):
    spec = qemu.GuestSpec(argv=argv, budget_s=1200)
    d = tempfile.mkdtemp()
    args = qemu.build_args(spec, b + "/kernel.bin", b + "/disk.pristine.img", d, 1)
    args += ["-plugin", os.path.join(HERE, "libprof.so") + ",out=" + os.path.abspath(out)]
    subprocess.run(["timeout", "800", "qemu-system-x86_64"] + args, stdin=subprocess.DEVNULL)
    print(open(d + "/serial.log", errors="replace").read()[-1500:])
syms = []
for l in subprocess.run(["nm", "-n", "--defined-only", b + "/kernel.bin"], capture_output=True, text=True).stdout.splitlines():
    a, t, n = l.split()[:3]
    if t in "tTwW": syms.append((int(a, 16), n))
addrs = [a for a, _ in syms]
fn = collections.Counter(); tot = kern = 0
for l in open(out):
    pc, n, k = l.split(); pc = int(pc, 16); c = int(n) * int(k); tot += c
    if pc < 0xffff800000000000: fn["[user]"] += c; continue
    kern += c
    i = bisect.bisect_right(addrs, pc) - 1
    fn[syms[i][1] if i >= 0 else hex(pc)] += c
print("total insn %d, kernel %d (%.1f%%)" % (tot, kern, 100 * kern / tot))
for f, c in fn.most_common(int(os.environ.get("TOP", "40"))):
    print("%6.2f%% %12d %s" % (100 * c / tot, c, f))
