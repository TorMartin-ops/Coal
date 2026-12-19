#!/usr/bin/env python3
"""A write that the ext2 driver refuses for lack of space leaves nothing readable behind (user-space harness).

Two cases, each on a fresh 8 MiB mke2fs image whose free blocks are filled with a mark (replay.poison_free):
- grow (4 KiB blocks): whole-page writes until ENOSPC. The refused write had put a new page in the cache without
  filling it; grown over that place, the file must read zeros there, not what the allocator left in the page.
- hole (1 KiB blocks): two blocks written into a hole with one block free. The first block is mapped before the
  second is refused; it must reach the disk as zeros, not keep the mark (on a used disk: a deleted file's data).
After both, e2fsck -fn must be clean.

usage: enospc.py [--harness DIR]
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "ext2crash"))
import replay  # noqa: E402


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--harness", default=None)
    a = ap.parse_args()
    harness = a.harness or os.path.join(tempfile.gettempdir(), "ext2host")
    if not a.harness:
        subprocess.run(["sh", os.path.join(HERE, "build.sh"), harness], check=True)
    checks = failed = 0

    def check(ok, what):
        nonlocal checks, failed
        checks += 1
        if not ok:
            failed += 1
            print("FAIL " + what)

    def run(mode, img):
        r = subprocess.run([os.path.join(harness, "ext2enospc"), mode, img], capture_output=True, text=True,
                           env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
        return r.returncode, r.stdout + r.stderr

    def value(text, name):
        m = re.search(r"^%s (-?\d+)" % name, text, re.M)
        return int(m.group(1)) if m else None

    with tempfile.TemporaryDirectory(prefix="ext2enospc-") as tmp:
        for case, bs in (("grow", 4096), ("hole", 1024)):
            img = os.path.join(tmp, case + ".img")
            subprocess.run(["truncate", "-s", "8M", img], check=True)
            subprocess.run([replay.mkext2.tool("mke2fs"), "-q", "-t", "ext2", "-b", str(bs), "-I", "256", img], check=True,
                           capture_output=True, env=replay.mkext2.env())
            marked, free = replay.poison_free(img, 1 << 30)
            check(len(marked) > 1000 and marked == free, "%s: the free blocks are marked (%d)" % (case, len(marked)))
            rc, out = run(case, img)
            check(rc == 0 and (value(out, "filled") or 0) > 4 << 20, "%s: the volume was filled: %s" % (case, out[-300:]))
            if case == "hole":
                check(value(out, "write") == -28, "hole: the write over the last free block is refused with ENOSPC: %s" % out[-200:])
                rc, out = run("read", img)
            check(rc == 0 and value(out, "nonzero") == 0,
                  "%s: %s bytes that nobody wrote are readable where the refused write was" % (case, value(out, "nonzero")))
            rc, text = replay.e2fsck(img, "n")
            check(rc == 0, "%s: e2fsck -fn: %s" % (case, text[-300:]))
    print("ext2 enospc: %d checks, %d failed" % (checks, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
