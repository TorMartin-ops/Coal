#!/usr/bin/env python3
"""How often a program waits for the disk while it makes files (user-space harness, exact counts).

A wait is a command of its own, a batch or a flush: under a hypervisor each is a notification, an interrupt and a sleep, and
they, not the bytes, were the time of a cp -a. Making directories, indirect blocks and replacing files must wait for
nothing; the sync afterwards takes a number of waits that does not grow with every file.

usage: waits.py --image IMG [--harness DIR]
"""
import argparse
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "ext2crash"))
import replay  # noqa: E402

# workload -> (waits allowed before the sync, in the sync)
LIMITS = {"mkdir": (2, 45), "indirect": (1, 11), "replace": (2, 45), "fsync": (0, 7), "dirty": (50, 350)}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--image", required=True)
    ap.add_argument("--harness", default=None)
    a = ap.parse_args()
    with tempfile.TemporaryDirectory(prefix="ext2waits-") as tmp:
        harness = a.harness or os.path.join(tmp, "harness")
        if not a.harness:
            subprocess.run(["sh", os.path.join(HERE, "build.sh"), harness], check=True)
        img = os.path.join(tmp, "w.img")
        replay.copy(a.image, img)
        r = subprocess.run([os.path.join(harness, "ext2crash"), "waits", img], capture_output=True, text=True,
                           env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
        rows = {w[0]: (int(w[1]), int(w[2])) for w in map(str.split, r.stdout.splitlines()) if len(w) == 3}
        errors = [line for line in r.stdout.splitlines() if line.startswith("error")]
        code, text = replay.e2fsck(img, "n")
    checks = [("the workloads ran", r.returncode == 0 and not errors, (r.stderr[-300:], errors[:3])),
              ("e2fsck is clean", code == 0, text[-300:])]
    for name, limit in LIMITS.items():
        got = rows.get(name, (1 << 30, 1 << 30))
        print("%-9s %d waits, %d in the sync" % ((name,) + got))
        checks += [("%s: %s" % (name, what), got[i] <= limit[i], "%d waits, at most %d allowed" % (got[i], limit[i]))
                   for i, what in enumerate(("before the sync", "in the sync"))]
    bad = [c for c in checks if not c[1]]
    for what, _, why in bad:
        print("FAIL %s: %s" % (what, why))
    print("ext2 waits: %d checks, %d failed" % (len(checks), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
