#!/usr/bin/env python3
"""Run guest tests on the race-checker kernel (COAL_RACECHECK, docs/testing/racecheck.md) and collect its reports.

  racecheck.py run BUILD_DIR [--select GLOB,...] [--seeds 1,2,3] [--smp N] [--out DIR] [--known FILE] [--cmdline WORDS]
                           [--disk ram|virtio] [--verdict GLOB,...]
  racecheck.py build BUILD_DIR                      configure (test profile + COAL_RACECHECK) and build
  racecheck.py parse DIR SERIAL.log...              symbolise and group the reports of saved serial logs with DIR/kernel.bin
                                                    (DIR: the OUT directory of the run, which keeps the kernel that made them)

`run` boots one guest per test and seed (the deterministic guest tests of the `guest` and `threads` suites, each under
-icount with coal.seed=SEED, which also seeds the checker), keeps every serial log in OUT, and prints the distinct
reports: kind, the two code locations (function, file:line), the data symbol. Exit status 0 when every guest gave a
result and every report is listed in the known file (tools/sanitizers/racecheck_known.txt: one key and a reason per line).
The shared-memory inventory (RACE-INV lines, kind `shared`) is counted, shown with --inventory, and never fails a run.
The root disk is in guest RAM by default (--disk ram): with virtio-blk the host decides when a disk request completes,
and two runs of one seed went different ways from the first disk read on (poll_wake on a kernel without b1f5b4c lost
its poller in round 677, 0 and 0 in three runs of seed 1). Without host I/O, a seed at 1 CPU is the same run every time.
Guest time budgets are multiplied by --budget-scale (default 12): the checker adds a call to every memory access and
switches tasks thousands of times, so a test needs several times its usual guest time. Verdicts of the tests themselves
are printed but only a missing result (a hang, a panic) fails the run: tests that measure time cannot pass under the
checker and say nothing about races. The tests named with --verdict are the exception: their own FAIL fails the run too
(tests that check a race's effect directly, such as a lost wake-up, and do not measure time).
"""
import argparse
import bisect
import collections
import dataclasses
import fnmatch
import json
import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "tools", "testkit"))

REPORT = re.compile(r"RACE(?:-INV)?: (\S+) \[A=(0x[0-9a-f]+|0) B=(0x[0-9a-f]+|0) X=(0x[0-9a-f]+|0)\] (.*)")
STAT = re.compile(r"RACE-STAT: (.*)")
KNOWN = os.path.join(HERE, "racecheck_known.txt")
# Programs whose point is a measured time or a share of the CPU: run, but their own verdict is not the checker's business.
SUITES = ("guest", "threads")


class Symbols:
    """Function and data symbols of a kernel image, and file:line through addr2line."""

    def __init__(self, kernel):
        self.kernel = kernel
        out = subprocess.run(["nm", "-n", "-S", kernel], capture_output=True, text=True, check=True).stdout
        self.syms = []
        for line in out.splitlines():
            f = line.split()
            if len(f) == 4:
                self.syms.append((int(f[0], 16), int(f[1], 16), f[2], f[3]))
            elif len(f) == 3:
                self.syms.append((int(f[0], 16), 0, f[1], f[2]))
        self.addrs = [s[0] for s in self.syms]
        self.lines = {}

    def lookup(self, addr, kinds="tTbBdDrR"):
        i = bisect.bisect_right(self.addrs, addr) - 1
        while i >= 0:
            a, size, kind, name = self.syms[i]
            if kind in kinds:
                if addr - a < max(size, 1) or (size == 0 and addr - a < 0x1000):
                    return name, addr - a
                return None, 0
            i -= 1
        return None, 0

    def data(self, addr):
        name, off = self.lookup(addr, "bBdDrR")
        return "%s+%#x" % (name, off) if name and off else name

    def resolve_lines(self, addrs):
        need = sorted(a for a in set(addrs) if a and a not in self.lines)
        if not need:
            return
        out = subprocess.run(["addr2line", "-e", self.kernel, "-f", "-i"] + ["%#x" % (a - 1) for a in need],
                             capture_output=True, text=True).stdout.splitlines()
        # -i prints every inlined frame (function, file:line pairs); a new address starts where the count says. Run one by one
        # instead when the count does not fit (rare, only costs time).
        if len(out) == 2 * len(need):
            for a, i in zip(need, range(0, len(out), 2)):
                self.lines[a] = [(out[i], _short(out[i + 1]))]
            return
        for a in need:
            o = subprocess.run(["addr2line", "-e", self.kernel, "-f", "-i", "%#x" % (a - 1)], capture_output=True, text=True).stdout.splitlines()
            self.lines[a] = [(o[i], _short(o[i + 1])) for i in range(0, len(o) - 1, 2)]

    def code(self, addr):
        """(function, 'inner@file:line < outer@file:line') for a return address inside an instrumented access."""
        if not addr:
            return "-", "-"
        name, _ = self.lookup(addr, "tT")
        frames = self.lines.get(addr) or []
        return name or "?", " < ".join("%s@%s" % f for f in frames) or "?"


def _short(fileline):
    fileline = fileline.split(" (discriminator")[0]
    i = fileline.find("/kernel/")
    return fileline[i + 1:] if i >= 0 else fileline


def parse_log(text):
    """Reports of one serial log: dicts with kind, text, a, b, x and the backtrace lines that follow."""
    out, lines = [], text.splitlines()
    for n, line in enumerate(lines):
        m = REPORT.search(line)
        if not m:
            continue
        bt = []
        for nxt in lines[n + 1:n + 40]:
            if "RACE:" in nxt or "RACE-STAT" in nxt or "@@COALTEST" in nxt:
                break
            if re.search(r"#\d+|the other access|the earlier access", nxt):
                bt.append(re.sub(r"^\[[^\]]*\] \[\w+ *\] \w+: ", "", nxt).strip())
        out.append({"kind": m.group(1), "text": m.group(5), "a": int(m.group(2), 16), "b": int(m.group(3), 16),
                    "x": int(m.group(4), 16), "bt": bt})
    return out


def key_of(rep, syms):
    fa, _ = syms.code(rep["a"])
    fb, _ = syms.code(rep["b"])
    data = syms.data(rep["x"]) if rep["x"] else None
    if data:
        data = data.split("+")[0]
    return "%s %s %s %s" % (rep["kind"], fa, fb, data or "-")


def load_known(path):
    known = {}
    if path and os.path.exists(path):
        with open(path) as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                key, _, why = line.partition("  #")
                known[" ".join(key.split())] = why.strip()
    return known


def group(reports_by_run, syms):
    """key -> {count, runs, sample} over all runs; resolves file:line for every address first."""
    syms.resolve_lines([r[k] for reps in reports_by_run.values() for r in reps for k in ("a", "b")])
    groups = collections.OrderedDict()
    for run, reps in reports_by_run.items():
        for r in reps:
            g = groups.setdefault(key_of(r, syms), {"count": 0, "runs": [], "sample": None})
            g["count"] += 1
            if run not in g["runs"]:
                g["runs"].append(run)
            if g["sample"] is None:
                g["sample"] = {"kind": r["kind"], "text": r["text"], "a": syms.code(r["a"]), "b": syms.code(r["b"]),
                               "data": syms.data(r["x"]) if r["x"] else None, "bt": r["bt"], "run": run}
    return groups


def show(groups, known, inventory=True):
    """Prints the groups; returns how many reports (not inventory lines) the known file does not list."""
    new = 0
    for key, g in groups.items():
        s = g["sample"]
        shared = s["kind"] == "shared"
        if shared and not inventory:
            continue
        tag = "known" if key in known else "inv  " if shared else "NEW  "
        new += key not in known and not shared
        print("%s %s   (%d reports in %d runs, first: %s)" % (tag, key, g["count"], len(g["runs"]), s["run"]))
        print("      %s" % s["text"])
        print("      A %s  %s" % s["a"])
        print("      B %s  %s" % s["b"])
        if s["data"]:
            print("      data %s" % s["data"])
        if key in known:
            print("      why known: %s" % known[key])
    return new


def configure(build_dir):
    os.makedirs(build_dir, exist_ok=True)
    for cmd in (["cmake", "-S", os.path.join(REPO, "src", "CoalOS"), "-B", build_dir, "-DCOAL_PROFILE=test", "-DCOAL_RACECHECK=ON"],
                ["cmake", "--build", build_dir, "-j", str(os.cpu_count() or 2)]):
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if p.returncode:
            print(p.stdout[-3000:])
            sys.exit("race-checker build failed")
    pristine = os.path.join(build_dir, "disk.pristine.img")
    subprocess.run(["cp", "--sparse=always", os.path.join(build_dir, "disk.img"), pristine], check=True)
    return os.path.join(build_dir, "kernel.bin"), pristine


def select_tests(globs):
    from testkit import suites
    out = []
    for suite in suites.all_suites():
        if suite.name not in SUITES:
            continue
        for t in suite.tests:
            if t.guest is None or t.guest.fs != "ext2" or t.guest.profile != "virtio":
                continue
            ident = "%s/%s" % (suite.name, t.name)
            if not globs or any(fnmatch.fnmatch(ident, g) or fnmatch.fnmatch(t.name, g) for g in globs):
                out.append((ident, t))
    return out


def run(a):
    from testkit import qemu
    kernel, disk = configure(a.build_dir) if not a.no_build else (os.path.join(a.build_dir, "kernel.bin"), os.path.join(a.build_dir, "disk.pristine.img"))
    syms = Symbols(kernel)
    known = load_known(a.known)
    tests = select_tests([g for g in a.select.split(",") if g])
    seeds = [int(s) for s in a.seeds.split(",")]
    verdict_globs = [g for g in a.verdict.split(",") if g]
    os.makedirs(a.out, exist_ok=True)
    kept = os.path.join(a.out, "kernel.bin")            # the reports are addresses in this kernel: `parse OUT` needs it, not a later build
    shutil.copyfile(kernel, kept)
    kernel = kept
    if a.smp > 1:
        qemu.SMP = a.smp
    reports, bad, stats = collections.OrderedDict(), [], []
    for ident, t in tests:
        for seed in seeds:
            while a.hold_file and os.path.exists(a.hold_file):      # a file whose presence pauses the run (a shared host's gate)
                time.sleep(10)
            spec = dataclasses.replace(t.guest, budget_s=int(t.guest.budget_s * a.budget_scale),
                                       cmdline=list(t.guest.cmdline) + a.cmdline.split())
            t0 = time.monotonic()
            res = qemu.run_guest(spec, kernel, disk, seed, ram_root=a.disk == "ram")
            name = "%s-seed%d" % (ident.replace("/", "__"), seed)
            with open(os.path.join(a.out, name + ".log"), "w", errors="replace") as f:
                f.write(res.serial)
            reps = parse_log(res.serial)
            reports[name] = reps
            st = STAT.search(res.serial)
            stats.append({"run": name, "verdict": res.verdict, "detail": res.detail, "host_s": round(time.monotonic() - t0, 1),
                          "guest_s": round(res.guest_ns / 1e9, 1), "reports": len(reps), "stat": st.group(1) if st else ""})
            fatal = res.verdict in ("TIMEOUT", "CRASH", "PANIC", "WATCHDOG") or not st
            judged = res.verdict == "FAIL" and any(fnmatch.fnmatch(ident, g) or fnmatch.fnmatch(t.name, g) for g in verdict_globs)
            if fatal or judged:
                fatal = True
                bad.append("%s: %s %s" % (name, res.verdict, res.detail))
            print("%-9s %-44s %3d reports  guest %7.1f s  host %6.1f s  %s" % (
                res.verdict if not fatal else res.verdict + "!", name, len(reps), res.guest_ns / 1e9, time.monotonic() - t0,
                res.detail[:60]), flush=True)
    groups = group(reports, syms)
    print()
    new = show(groups, known, a.inventory)
    with open(os.path.join(a.out, "racecheck.json"), "w") as f:
        json.dump({"runs": stats, "groups": groups, "bad": bad}, f, indent=1)
    inv = sum(1 for g in groups.values() if g["sample"]["kind"] == "shared")
    print("\n%d runs, %d distinct reports (%d not in %s), %d inventory lines%s, %d runs without a result or with a judged FAIL" % (
        len(stats), len(groups) - inv, new, os.path.basename(a.known), inv, "" if a.inventory else " (--inventory shows them)", len(bad)))
    for b in bad:
        print("NO RESULT" if "FAIL" not in b.split(":")[1][:6] else "FAILED   ", b)
    return 1 if new or bad else 0


def parse(a):
    syms = Symbols(os.path.join(a.build_dir, "kernel.bin"))         # the build directory, or the OUT directory of a run (its kernel.bin)
    reports = collections.OrderedDict()
    for path in a.logs:
        with open(path, errors="replace") as f:
            reports[os.path.basename(path)] = parse_log(f.read())
    groups = group(reports, syms)
    new = show(groups, load_known(a.known))
    inv = sum(1 for g in groups.values() if g["sample"]["kind"] == "shared")
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"groups": groups}, f, indent=1)
    print("\n%d logs, %d distinct reports (%d not known), %d inventory lines" % (len(reports), len(groups) - inv, new, inv))
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build")
    b.add_argument("build_dir")
    r = sub.add_parser("run")
    r.add_argument("build_dir")
    r.add_argument("--no-build", action="store_true")
    r.add_argument("--select", default="", help="comma-separated globs over suite/test or test names (default: all of guest and threads)")
    r.add_argument("--seeds", default="1")
    r.add_argument("--smp", type=int, default=1)
    r.add_argument("--budget-scale", type=float, default=12.0)
    r.add_argument("--cmdline", default="", help="more kernel options, e.g. 'coal.race=panic coal.racemax=6'")
    r.add_argument("--verdict", default="", help="comma-separated globs: tests whose own FAIL fails the run (they check a race's effect, not time)")
    r.add_argument("--disk", choices=("ram", "virtio"), default="ram",
                   help="root disk in guest RAM (default: no host I/O, a seed is the same run every time) or on virtio-blk")
    r.add_argument("--out", default=os.path.join(REPO, "build", "racecheck-results"))
    r.add_argument("--known", default=KNOWN)
    r.add_argument("--hold-file", default=os.environ.get("COAL_RACE_HOLD_FILE", ""))
    r.add_argument("--inventory", action="store_true", help="also print the shared-memory inventory (RACE-INV lines); it never fails the run")
    p = sub.add_parser("parse")
    p.add_argument("build_dir")
    p.add_argument("logs", nargs="+")
    p.add_argument("--known", default=KNOWN)
    p.add_argument("--json", default="")
    a = ap.parse_args()
    if a.cmd == "build":
        configure(a.build_dir)
        return 0
    return run(a) if a.cmd == "run" else parse(a)


if __name__ == "__main__":
    sys.exit(main())
