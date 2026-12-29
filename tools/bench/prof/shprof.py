#!/usr/bin/env python3
"""Where the instructions of a shell workload go: per system call, per process phase and per kernel function.

    shprof.py run BUILD_DIR OUT_DIR [NAME...]      profile the workloads of ../workloads.py (default: all) into OUT_DIR
    shprof.py sum OUT_DIR [BEFORE_DIR]             per workload: instructions, disk requests, flushes, forks, execve calls
    shprof.py calls OUT_DIR NAME                   system calls, exceptions and interrupts entered (delta to the base run)
    shprof.py entries OUT_DIR NAME [UNITS]         instructions per kernel entry and phase; IN=phase:entry[,..] lists
                                                   the functions inside one (TOP=N, SUB=N rows)
    shprof.py funcs OUT_DIR NAME                   kernel functions by their own instructions and call counts
    shprof.py user OUT_DIR NAME BUILD_DIR [UNITS]  user-mode functions of the shell (phases sh and forked) and of the
                                                   commands it runs (phase cmd: coalbox) by their own instructions

Each workload boots one guest the way the test kit does (TCG, one CPU, icount) with the prof plugin (build.sh) in its
syms= mode and runs `/bin/sh /w.sh`. Every figure is the difference to the workload's base run (see workloads.py), so
boot and shell start-up cancel; the runs are deterministic. A disk request is one call of blk_rw (one virtio-blk or
ATA command); instruction counts do not show what such a request costs on real hardware, so count them as well.
CMDLINE="coal.flush=0" (kernel command line words) turns the flush thread off: under icount the guest's clock runs at
64 ns per instruction, so the 5 s flusher fires far more often per workload than on real hardware; without it the disk
requests are those the workload itself waited for ("before the sync") plus those of the sync that init makes before
power-off.
Phases: "sh" is the shell, "forked" a child between fork and execve, "cmd" between execve and exit. The plugin's state
is global: what init's poll loop and kernel threads execute lands in the entry that was open at the time.
"""
import bisect
import collections
import os
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "testkit"))
sys.path.insert(0, os.path.join(HERE, ".."))
import workloads  # noqa: E402
from testkit import qemu, slots  # noqa: E402

KERNEL_HALF = 0xffff800000000000


def run(build, out, name):
    while os.path.exists("/tmp/gate_load.lock"):            # a merge gate measures on this host: stay out of its way
        time.sleep(5)
    files = {"/w.sh": workloads.SCRIPTS[name].encode()}
    spec = qemu.GuestSpec(argv=["/bin/sh", "/w.sh"], budget_s=3000, files=files, cmdline=os.environ.get("CMDLINE", "").split())
    d = tempfile.mkdtemp(prefix="shprof-")
    disk = qemu.with_files(os.path.join(build, "disk.pristine.img"), files, os.path.join(d, "disk.img"))
    args = qemu.build_args(spec, os.path.join(build, "kernel.bin"), disk, d, 1)
    prof, symf = os.path.join(out, name + ".prof"), os.path.join(out, name + ".syms")
    nm = subprocess.run(["nm", "-n", "--defined-only", os.path.join(build, "kernel.bin")], capture_output=True, text=True)
    with open(symf, "w") as f:
        for line in nm.stdout.splitlines():
            a, t, n = line.split()[:3]
            if t in "tTwW":
                f.write("%s %s\n" % (a, n))
    args += ["-plugin", "%s,out=%s,syms=%s" % (os.path.join(HERE, "libprof.so"), prof, symf)]
    with slots.acquire("shprof"):                           # one guest at a time on this host, like the test kit
        subprocess.run(["timeout", "1500", "qemu-system-x86_64"] + args, stdin=subprocess.DEVNULL)
    serial = open(os.path.join(d, "serial.log"), errors="replace").read()
    subprocess.run(["rm", "-rf", d])
    ok = "@@COALTEST exit=0 signal=0 timeout=0" in serial          # no key: this runs our own benchmark
    print("%-24s %s" % (name, "ok" if ok else "FAILED\n" + serial[-1500:]))
    return ok


def funcs(out, name):
    """(instructions per function, calls per function, total)"""
    syms = []
    for line in open(os.path.join(out, name + ".syms")):
        a, n = line.split()
        syms.append((int(a, 16), n))
    addrs, at = [a for a, _ in syms], dict(syms)
    fn, calls = collections.Counter(), collections.Counter()
    for line in open(os.path.join(out, name + ".prof")):
        pc, n, k = line.split()
        pc, c = int(pc, 16), int(n) * int(k)
        if pc < KERNEL_HALF:
            fn["[user]"] += c
            continue
        i = bisect.bisect_right(addrs, pc) - 1
        fn[syms[i][1] if i >= 0 else hex(pc)] += c
        if pc in at:
            calls[at[pc]] += int(n)
    return fn, calls


def entries(out, name):
    """(instructions per (phase, entry, function), times entered per (phase, entry))"""
    cells, ents = collections.Counter(), collections.Counter()
    for line in open(os.path.join(out, name + ".prof.incl")):
        p, e, f, n = line.split()
        if f == "#before_sync":
            ents[("-", "disk_before_sync")] = int(n)
        elif f == "#":
            ents[(p, e)] += int(n)
        else:
            cells[(p, e, f)] += int(n)
    return cells, ents


def user_pcs(out, name):
    """(instructions per (program, pc),): the shell's blocks (phases sh and forked) and the commands' (cmd)."""
    c = collections.Counter()
    for line in open(os.path.join(out, name + ".prof.user")):
        p, pc, n = line.split()
        c[("coalbox" if p == "cmd" else "shell", int(pc, 16))] += int(n)
    return (c,)


def user_syms(build, prog):
    """Sorted (address, name) of a user program. The installed ELF is stripped: link it once more without -s (the
    text does not move) next to it."""
    sym = os.path.join(build, prog + ".sym.elf")
    link = open(os.path.join(build, "CMakeFiles", prog + ".dir", "link.txt")).read().split()
    link = [w for w in link if w != "-s"]
    link[link.index("-o") + 1] = sym
    subprocess.run(link, cwd=build, check=True)
    nm = subprocess.run(["nm", "-n", "--defined-only", sym], capture_output=True, text=True, check=True)
    return [(int(a, 16), n) for a, t, n in (line.split()[:3] for line in nm.stdout.splitlines() if len(line.split()) >= 3) if t in "tTwW"]


def delta(load, out, name):
    b = load(out, name)
    base = workloads.BASE[name]
    if not base:
        return b
    a = load(out, base)
    return tuple(collections.Counter({k: y[k] - x[k] for k in set(x) | set(y)}) for x, y in zip(a, b))


def summary(out):
    rows = {}
    for name in workloads.ORDER[1:]:
        if not os.path.exists(os.path.join(out, name + ".prof")):
            continue
        fn, calls = delta(funcs, out, name)
        _, ents = delta(entries, out, name)
        rows[name] = (sum(fn.values()), calls["blk_rw"], ents[("-", "disk_before_sync")], calls["blk_flush"],
                      calls["sc_fork"] + calls["sc_vfork"] + calls["sc_clone"], calls["sc_execve"])
    return rows


def main():
    cmd, out = sys.argv[1], None
    top = int(os.environ.get("TOP", "40"))
    if cmd == "run":
        build, out = os.path.abspath(sys.argv[2]), os.path.abspath(sys.argv[3])
        os.makedirs(out, exist_ok=True)
        ok = [run(build, out, n) for n in (sys.argv[4:] or workloads.ORDER)]
        sys.exit(0 if all(ok) else 1)
    out = sys.argv[2]
    if cmd == "sum":
        cur, old = summary(out), summary(sys.argv[3]) if len(sys.argv) > 3 else None
        print("| workload | insn | disk requests | before the sync | flushes | forks | execve calls |" + (" insn before | change |" if old else ""))
        print("| --- | ---: | ---: | ---: | ---: | ---: | ---: |" + (" ---: | ---: |" if old else ""))
        for k, v in cur.items():
            print("| %s | %d | %d | %d | %d | %d | %d |" % ((k,) + v)
                  + (" %d | %.2fx |" % (old[k][0], old[k][0] / v[0]) if old and k in old else ""))
    elif cmd == "calls":
        _, ents = delta(entries, out, sys.argv[3])
        tot = collections.Counter()
        for (p, e), n in ents.items():
            if p != "-":
                tot[e] += n
        print(" ".join("%s=%d" % (e[3:] if e.startswith("sc_") else e, n) for e, n in tot.most_common() if n))
    elif cmd == "entries":
        units = float(sys.argv[4]) if len(sys.argv) > 4 else 1.0
        cells, ents = delta(entries, out, sys.argv[3])
        per = collections.Counter()
        for (p, e, _), n in cells.items():
            per[(p, e)] += n
        tot = sum(per.values())
        print("total insn %d; per unit (/%g) %.0f" % (tot, units, tot / units))
        print("%-7s %-22s %12s %7s %9s %10s %9s" % ("phase", "entry", "insn", "share", "entered", "insn/entry", "insn/unit"))
        for (p, e), n in per.most_common(top):
            c = ents[(p, e)]
            print("%-7s %-22s %12d %6.2f%% %9d %10.0f %9.0f" % (p, e, n, 100.0 * n / tot, c, n / c if c > 0 else 0, n / units))
        phases = collections.Counter()
        for (p, _), n in per.items():
            phases[p] += n
        print("by phase: " + ", ".join("%s %d (%.1f%%)" % (p, n, 100.0 * n / tot) for p, n in phases.most_common()))
        for want in filter(None, os.environ.get("IN", "").split(",")):
            p, e = want.split(":")
            inside = sorted(((n, f) for (pp, ee, f), n in cells.items() if (pp, ee) == (p, e)), reverse=True)
            print("--- inside %s %s (insn %d)" % (p, e, per[(p, e)]))
            for n, f in inside[:int(os.environ.get("SUB", "25"))]:
                print("   %12d %6.2f%% %9.0f/unit %s" % (n, 100.0 * n / max(1, per[(p, e)]), n / units, f))
    elif cmd == "funcs":
        fn, calls = delta(funcs, out, sys.argv[3])
        tot = sum(fn.values())
        print("total insn %d (user %d = %.1f%%, kernel %d)" % (tot, fn["[user]"], 100.0 * fn["[user]"] / tot, tot - fn["[user]"]))
        for f, c in fn.most_common(top):
            print("%6.2f%% %12d  calls %9d  %s" % (100.0 * c / tot, c, calls[f], f))
    elif cmd == "user":
        build = os.path.abspath(sys.argv[4])
        units = float(sys.argv[5]) if len(sys.argv) > 5 else 1.0
        (pcs,) = delta(user_pcs, out, sys.argv[3])
        fn = collections.Counter()
        tables = {}
        for (prog, pc), n in pcs.items():
            if prog not in tables:
                tables[prog] = user_syms(build, prog)
            t = tables[prog]
            i = bisect.bisect_right(t, (pc, "\xff")) - 1
            fn[(prog, t[i][1] if i >= 0 else hex(pc))] += n
        tot = sum(fn.values())
        print("user-mode insn %d; per unit (/%g) %.0f; shell %d, commands %d" % (
            tot, units, tot / units, sum(n for (p, _), n in fn.items() if p == "shell"), sum(n for (p, _), n in fn.items() if p != "shell")))
        for (prog, f), n in fn.most_common(top):
            print("%6.2f%% %12d %9.0f/unit  %-8s %s" % (100.0 * n / tot, n, n / units, prog, f))
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
