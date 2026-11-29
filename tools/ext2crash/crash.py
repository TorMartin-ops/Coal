#!/usr/bin/env python3
"""Crash-consistency check of the ext2 driver: cut the power at seeded points of a write workload.

For every seed: run the workload on a fresh image with a write log, rebuild the disk as it would look after a power
cut at many seeded points, and check it:
  1. e2fsck -fn reports only damage that ext2 without a journal can have (see replay.py), nothing fatal;
  2. e2fsck -fy repairs the image, and a second e2fsck -fn is clean;
  3. the repaired image mounts and every file that an fsync had made durable reads back with the right contents.

usage: crash.py --image IMG [--seeds N] [--rounds N] [--cuts N] [--mode prefix|reorder|both] [--harness DIR]
The workload runs in the user-space harness (tools/ext2host); suites.py registers this as a testkit test.
"""
import argparse
import re
import collections
import os
import subprocess
import sys
import tempfile

import replay


def run_workload(harness, pristine, work, log, seed, rounds):
    replay.copy(pristine, work)
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")
    r = subprocess.run([os.path.join(harness, "ext2crash"), "run", work, log, str(seed), str(rounds)], capture_output=True,
                       text=True, env=env)
    if r.returncode:
        raise RuntimeError("workload failed (seed %d):\n%s" % (seed, r.stderr[-2000:]))
    return r.stdout


def verify(harness, image, manifest_text, tmp):
    mf = os.path.join(tmp, "manifest")
    with open(mf, "w") as f:
        f.write(manifest_text)
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")
    r = subprocess.run([os.path.join(harness, "ext2crash"), "verify", image, mf, "/crash"], capture_output=True, text=True, env=env)
    return r.returncode, r.stderr


def check_cut(harness, img, events, g, tmp, tally, label):
    """Returns a list of problems (empty when the cut is fine)."""
    found = check_cut_(harness, img, events, g, tmp, tally, label)
    if found and KEEP:
        os.makedirs(KEEP, exist_ok=True)
        replay.copy(img, os.path.join(KEEP, label.replace(" ", "_").replace("+", "p") + ".img"))
    return found


KEEP = None


def check_cut_(harness, img, events, g, tmp, tally, label):
    """Returns a list of problems (empty when the cut is fine)."""
    problems = []
    rc, text = replay.e2fsck(img, "n")
    leak, order, fatal = replay.classify(text)
    for kind, lines in (("leak", leak), ("order", order), ("fatal", fatal)):
        for line in lines:
            tally[kind][re.sub(r"\d+", "N", line)[:90]] += 1
    if fatal:
        problems.append("%s: e2fsck -fn reports damage ext2 must not have: %s" % (label, " | ".join(fatal[:4])))
    if order:
        tally["cuts_with_order"] += 1
    fixed = img + ".fixed"
    replay.copy(img, fixed)
    rc, text = replay.e2fsck(fixed, "y")
    if rc > 1:
        problems.append("%s: e2fsck -fy could not repair it (exit %d): %s" % (label, rc, text[-300:].replace("\n", " | ")))
        return problems
    rc, text = replay.e2fsck(fixed, "n")
    if rc:
        problems.append("%s: still damaged after e2fsck -fy: %s" % (label, text[-300:].replace("\n", " | ")))
        return problems
    rc, err = verify(harness, fixed, replay.manifest_for(events, g), tmp)
    if rc:
        problems.append("%s: repaired image does not match what was fsynced (round %d durable): %s" % (label, g, err.strip()[-400:]))
    os.unlink(fixed)
    return problems


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--image", required=True)
    ap.add_argument("--harness", default=None)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--seeds", type=int, default=2)
    ap.add_argument("--rounds", type=int, default=14)
    ap.add_argument("--cuts", type=int, default=24)
    ap.add_argument("--mode", default="both", choices=("prefix", "reorder", "both"))
    ap.add_argument("--keep", default=None, help="directory that receives the image, log and events of every failing cut")
    a = ap.parse_args()
    global KEEP
    KEEP = a.keep
    harness = a.harness or os.environ.get("EXT2HOST_BUILD", "/tmp/eh")
    tally = {"leak": collections.Counter(), "order": collections.Counter(), "fatal": collections.Counter(), "cuts_with_order": 0}
    problems, ncuts = [], 0
    modes = ("prefix", "reorder") if a.mode == "both" else (a.mode,)
    with tempfile.TemporaryDirectory(prefix="ext2crash-") as tmp:
        for seed in range(a.seed, a.seed + a.seeds):
            work, log = os.path.join(tmp, "work.img"), os.path.join(tmp, "log")
            events = replay.parse_events(run_workload(harness, a.image, work, log, seed, a.rounds))
            if KEEP:
                os.makedirs(KEEP, exist_ok=True)
                replay.copy(log, os.path.join(KEEP, "seed%d.log" % seed))
            entries, _ = replay.parse_log(log)
            marks = replay.marks_of(log, entries)
            print("seed %d: %d log entries, %d flushes, %d marks" % (seed, len(entries), sum(1 for e in entries if e.flags & 1), len(marks)))
            for mode in modes:
                run = os.path.join(tmp, "run.img")
                replay.copy(a.image, run)
                done = 0
                for cut in replay.pick_cuts(entries, seed * 7919 + (mode == "reorder"), a.cuts, mode):
                    replay.apply(run, log, entries, done, cut.upto)
                    done = cut.upto
                    img = os.path.join(tmp, "cut.img")
                    replay.copy(run, img)
                    replay.apply(img, log, entries, 0, 0, cut.subset)
                    g = replay.durable_round(marks, cut.upto)
                    label = "seed %d %s cut %d%s" % (seed, mode, cut.upto, "+%d" % len(cut.subset) if cut.subset else "")
                    problems += check_cut(harness, img, events, g, tmp, tally, label)
                    ncuts += 1
                    os.unlink(img)
    print("%d cuts checked" % ncuts)
    for kind in ("leak", "order", "fatal"):
        for name, n in tally[kind].most_common():
            print("  %-6s %5d  %s" % (kind, n, name))
    print("cuts with write-order damage: %d" % tally["cuts_with_order"])
    for p in problems[:20]:
        print("FAIL " + p)
    print("crash: %d cuts, %d problems" % (ncuts, len(problems)))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
