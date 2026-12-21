#!/usr/bin/env python3
"""Crash-consistency check of the ext2 driver: cut the power at seeded points of a write workload.

For every seed: run the workload on a fresh image with a write log, rebuild the disk as it would look after a power
cut at many seeded points, and check it:
  1. e2fsck -fn reports only damage that ext2 without a journal can have (see replay.py), nothing fatal;
  2. e2fsck -fy repairs the image, and a second e2fsck -fn is clean;
  3. the repaired image mounts and every file that an fsync had made durable reads back with the right contents;
  4. no file, fsynced or not, shows a block it did not write: the free blocks of the image are filled with a mark
     before the workload runs (replay.poison_free), and the mark must not be readable in any file afterwards.

usage: crash.py --image IMG [--seeds N] [--rounds N] [--cuts N] [--mode prefix|reorder|both] [--harness DIR] [--midsync N]
       crash.py --image IMG --qemu --build DIR [--guest-verify N] ...
The workload runs in the user-space harness (tools/ext2host), or with --qemu in a Coal guest whose disk is wrapped in
QEMU's blklogwrites (the log is then QEMU's own); step 3 can also be done by a guest (--guest-verify N cuts per seed).
suites.py registers both as testkit tests.
"""
import argparse
import re
import collections
import os
import subprocess
import sys
import tempfile

import replay


def run_workload(harness, pristine, work, log, seed, rounds, midsync=0):
    replay.copy(pristine, work)
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")
    r = subprocess.run([os.path.join(harness, "ext2crash"), "run", work, log, str(seed), str(rounds), str(midsync)], capture_output=True,
                       text=True, env=env)
    if r.returncode:
        raise RuntimeError("workload failed (seed %d):\n%s" % (seed, r.stderr[-2000:]))
    return r.stdout


def run_workload_qemu(build, pristine, work_dir, seed, rounds, flush_ms=0, midsync=0):
    """Runs the workload in a guest. Returns (events text, path of QEMU's write log, the guest's result)."""
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "testkit"))
    from testkit import qemu
    log = os.path.join(work_dir, "writes.log")
    spec = qemu.GuestSpec(argv=["/usr/bin/ext2_crash", str(seed), str(rounds), "/var/crash", str(midsync)], budget_s=3000, log_writes=log,
                          cmdline=["coal.flush=%d" % flush_ms] + ([] if flush_ms else ["coal.iodelay=1000:%d" % seed]))
    # Without a flusher the guest's writes are meant to be the same on every run, but when a disk request completes
    # was the host's timing, so where the workload stood when a write landed (and so what each crash cut leaves) changed
    # between runs. coal.iodelay gives every request a fixed, seeded guest-time cost.
    res = qemu.run_guest(spec, os.path.join(build, "kernel.bin"), pristine, seed, workdir=work_dir, keep=True)
    if res.verdict != "PASS":
        raise RuntimeError("guest workload %s (seed %d): %s\n%s" % (res.verdict, seed, res.detail, res.serial[-1500:]))
    return res.serial, log


def verify_guest(build, image, manifest_text, work_dir, seed):
    """Boots Coal on the repaired image and runs ext2_verify there; returns (status, output)."""
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "testkit"))
    from testkit import qemu
    spec = qemu.GuestSpec(argv=["/usr/bin/ext2_verify", "/var/manifest", "/var/crash"], budget_s=120,
                          files={"/var/manifest": manifest_text.encode()})
    res = qemu.run_guest(spec, os.path.join(build, "kernel.bin"), image, seed, workdir=work_dir, keep=False)
    return (0 if res.verdict == "PASS" else 1), res.detail + "\n" + res.serial[-600:]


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
BLK = 0                       # block size of the image


GUEST = None                  # (build dir, cuts per seed, counter) when a guest also verifies some repaired images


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
    manifest = replay.manifest_for(events, g, BLK)
    rc, err = verify(harness, fixed, manifest, tmp)
    if rc:
        problems.append("%s: repaired image does not match what was fsynced (round %d durable): %s" % (label, g, err.strip()[-400:]))
    elif GUEST and GUEST["left"] > 0:
        GUEST["left"] -= 1
        rc, err = verify_guest(GUEST["build"], fixed, manifest, os.path.join(tmp, "guest"), 1)
        tally["guest_verified"] += 1
        if rc:
            problems.append("%s: Coal does not read the repaired image back (round %d durable): %s" % (label, g, err.strip()[-400:]))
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
    ap.add_argument("--qemu", action="store_true", help="run the workload in a Coal guest and take QEMU's own write log")
    ap.add_argument("--build", default=None, help="coaltest build directory (kernel.bin, disk.pristine.img) for --qemu")
    ap.add_argument("--guest-verify", type=int, default=0, help="cuts per seed that a guest verifies after e2fsck -fy")
    ap.add_argument("--flush", type=int, default=0, help="--qemu: the guest's flusher interval in ms (0: no flusher, so the "
                    "disk writes depend only on the workload; with one, idle waits warp the guest clock and the log varies)")
    ap.add_argument("--midsync", type=int, default=0, help="the workload calls sync after about one write in N: what the "
                    "flusher does to a file that is being written, at seeded points (0: never)")
    ap.add_argument("--poison", type=int, default=2048, help="free blocks per group that are filled with the stale mark "
                    "before the workload (0: none)")
    ap.add_argument("--keep", default=None, help="directory that receives the image, log and events of every failing cut")
    a = ap.parse_args()
    global KEEP, GUEST, BLK
    KEEP = a.keep
    BLK = replay.block_size(a.image)
    harness = a.harness or os.path.join(a.build or tempfile.gettempdir(), "ext2host")
    if not a.harness:
        subprocess.run(["sh", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "ext2host", "build.sh"), harness],
                       check=True)
    tally = collections.defaultdict(collections.Counter)
    tally["cuts_with_order"] = tally["guest_verified"] = tally["marked_written"] = 0
    problems, ncuts = [], 0
    modes = ("prefix", "reorder") if a.mode == "both" else (a.mode,)
    with tempfile.TemporaryDirectory(prefix="ext2crash-") as tmp:
        if a.poison:
            marked = os.path.join(tmp, "marked.img")
            replay.copy(a.image, marked)
            poisoned, free = replay.poison_free(marked, a.poison)
            a.image = marked
        for seed in range(a.seed, a.seed + a.seeds):
            work, log = os.path.join(tmp, "work.img"), os.path.join(tmp, "log")
            if a.qemu:
                text, log = run_workload_qemu(a.build, a.image, tmp, seed, a.rounds, a.flush, a.midsync)
            else:
                text = run_workload(harness, a.image, work, log, seed, a.rounds, a.midsync)
            events = replay.parse_events(text)
            GUEST = {"build": a.build, "left": a.guest_verify} if a.guest_verify else None
            if KEEP:
                os.makedirs(KEEP, exist_ok=True)
                replay.copy(log, os.path.join(KEEP, "seed%d.log" % seed))
                with open(os.path.join(KEEP, "seed%d.events" % seed), "w") as ev:
                    ev.write(text)
            entries, _ = replay.parse_log(log)
            marks = replay.marks_of(log, entries)
            print("seed %d: %d log entries, %d flushes, %d marks" % (seed, len(entries), sum(1 for e in entries if e.flags & 1), len(marks)))
            if a.poison:
                spb = BLK // replay.SECTOR
                wrote = {b for e in entries if e.nsec and not e.flags & 1 for b in range(e.sector // spb, (e.sector + e.nsec) // spb)}
                tally["marked_written"] += len(wrote & poisoned)
                if wrote & free - poisoned:
                    problems.append("seed %d: the workload wrote %d free blocks that carry no stale mark: raise --poison"
                                    % (seed, len(wrote & free - poisoned)))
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
                    g = replay.durable_round(marks, cut.upto, cut.subset)
                    label = "seed %d %s cut %d%s" % (seed, mode, cut.upto, "+%d" % len(cut.subset) if cut.subset else "")
                    problems += check_cut(harness, img, events, g, tmp, tally, label)
                    ncuts += 1
                    os.unlink(img)
    print("%d cuts checked" % ncuts)
    for kind in ("leak", "order", "fatal"):
        for name, n in tally[kind].most_common():
            print("  %-6s %5d  %s" % (kind, n, name))
    print("cuts with write-order damage: %d, repaired images read back by a guest: %d" % (tally["cuts_with_order"], tally["guest_verified"]))
    if a.poison:
        print("free blocks marked as stale: %d, of which the workloads wrote %d (and no free block without the mark)"
              % (len(poisoned), tally["marked_written"]))
    for p in problems[:20]:
        print("FAIL " + p)
    print("crash: %d cuts, %d problems" % (ncuts, len(problems)))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
