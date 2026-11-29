#!/usr/bin/env python3
"""Differential fuzz of the ext2 driver against the host file system, on images made by mke2fs.

The driver runs in a user-space harness (build.sh). Each case formats an image with other mke2fs options (block size,
inode size, features), applies a seeded operation sequence to the driver and to a host directory, compares every result
and the final trees, remounts now and then, and finishes with e2fsck -fn.

usage: fuzz.py [--ops N] [--seeds N] [--harness DIR]
"""
import argparse
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
CASES = (("1024", "128", "^dir_index,^resize_inode"), ("2048", "256", "^dir_index"), ("4096", "256", "dir_index,resize_inode"),
         ("1024", "256", "^dir_index,^sparse_super,^resize_inode"), ("4096", "128", "^dir_index,^resize_inode,^filetype"))


def e2fsck(img):
    r = subprocess.run(["e2fsck", "-fn", img], capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ops", type=int, default=1500)
    ap.add_argument("--seeds", type=int, default=2)
    ap.add_argument("--harness", default=None)
    a = ap.parse_args()
    with tempfile.TemporaryDirectory(prefix="ext2fuzz-") as tmp:
        harness = a.harness or os.path.join(tmp, "harness")
        if not a.harness:
            subprocess.run(["sh", os.path.join(HERE, "build.sh"), harness], check=True)
        checks = failed = 0
        for i, (bs, isz, feat) in enumerate(CASES):
            for seed in range(1, a.seeds + 1):
                img, host = os.path.join(tmp, "a.img"), os.path.join(tmp, "host")
                if os.path.exists(img):
                    os.unlink(img)
                subprocess.run(["rm", "-rf", host])
                os.mkdir(host)
                subprocess.run(["truncate", "-s", "64M", img], check=True)
                subprocess.run(["mke2fs", "-q", "-t", "ext2", "-b", bs, "-I", isz, "-O", feat, img],
                               check=True, capture_output=True)
                r = subprocess.run([os.path.join(harness, "ext2fuzz"), img, host, str(seed * 31 + i), str(a.ops), "150"],
                                   capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
                rc, text = e2fsck(img)
                label = "bs=%s inode=%s %s seed=%d" % (bs, isz, feat, seed)
                checks += 2
                if r.returncode or " 0 mismatches" not in r.stdout + r.stderr:
                    failed += 1
                    print("FAIL %s: %s" % (label, (r.stdout + r.stderr)[-800:]))
                if rc:
                    failed += 1
                    print("FAIL %s: e2fsck: %s" % (label, text[-500:]))
        print("ext2host fuzz: %d checks, %d failed" % (checks, failed))
        return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
