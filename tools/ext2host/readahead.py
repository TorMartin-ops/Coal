#!/usr/bin/env python3
"""The inode table is read ahead, and a block that cannot be read only fails the inodes in it (user-space harness).

An 8 MiB mke2fs image (4 KiB blocks, 256-byte inodes: 16 per block) with 200 files made by debugfs, so that their
inodes fill 13 blocks of the table. The probe stats files from different table blocks and prints how many disk
commands the mount and the lookups took.
- all blocks readable: every stat succeeds, and reading the table takes fewer commands than it has blocks in use;
- the block behind the first table block is bad (EXT2HOST_BAD_LBA): files whose inodes are in readable blocks are
  found, the file whose inode is in the bad block gets an error, nothing crashes (ASAN/UBSAN);
- the first table block is bad: the mount fails cleanly.

usage: readahead.py [--harness DIR]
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

BS, PER_BLOCK, NFILES = 4096, 16, 200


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

    with tempfile.TemporaryDirectory(prefix="ext2ra-") as tmp:
        img, src, cmds = os.path.join(tmp, "ra.img"), os.path.join(tmp, "src"), os.path.join(tmp, "cmds")
        subprocess.run(["truncate", "-s", "8M", img], check=True)
        subprocess.run([replay.mkext2.tool("mke2fs"), "-q", "-t", "ext2", "-b", str(BS), "-I", "256", img], check=True,
                       capture_output=True, env=replay.mkext2.env())
        with open(src, "w") as f:
            f.write("x")
        with open(cmds, "w") as f:
            f.write("".join("write %s f%d\n" % (src, k) for k in range(NFILES)))
        subprocess.run([replay.mkext2.tool("debugfs"), "-w", "-f", cmds, img], check=True, capture_output=True, env=replay.mkext2.env())

        def where(name):                                    # (inode table block, inode) of a file
            out = subprocess.run([replay.mkext2.tool("debugfs"), "-R", "imap " + name, img], capture_output=True, text=True,
                                 env=replay.mkext2.env()).stdout
            m = re.search(r"Inode (\d+) is part of block group \d+\s+located at block (\d+)", out)
            return int(m.group(2)), int(m.group(1))

        first, _ = where("f0")
        names = {}                                          # table block -> a file whose inode is in it
        for k in range(NFILES):
            names.setdefault(where("f%d" % k)[0], "/f%d" % k)
        blocks = sorted(names)
        check(blocks[0] == first and len(blocks) >= 12 and blocks == list(range(first, first + len(blocks))),
              "the files' inodes fill a row of table blocks: %s" % blocks)

        def probe(bad=None):
            env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")
            if bad is not None:
                env["EXT2HOST_BAD_LBA"] = str(bad * BS // 512)
            r = subprocess.run([os.path.join(harness, "ext2xattr"), img] + [names[b] for b in blocks], capture_output=True, text=True, env=env)
            stats = [int(x) for x in re.findall(r"^stat (?:\S+ )?(-?\d+)", r.stdout, re.M)]
            m = re.search(r"^commands (\d+)", r.stdout, re.M)
            return r.returncode, stats, int(m.group(1)) if m else None, (r.stdout + r.stderr)[-600:]

        rc, stats, commands, text = probe()
        check(rc == 0 and len(stats) == len(blocks) and not any(stats), "every file is found: %s" % text)
        # mount and lookups without the table: superblock, group descriptors, bitmaps..., the root directory: under 10
        check(commands is not None and commands < 10 + len(blocks) // 2,
              "the %d table blocks were read with fewer commands than blocks (%s commands in all)" % (len(blocks), commands))
        rc, stats, commands, text = probe(bad=blocks[1])
        check(rc == 0 and len(stats) == len(blocks) and stats[1] != 0 and not any(stats[:1] + stats[2:]),
              "a bad block behind the first fails only its own inodes: %s %s" % (stats, text))
        rc, stats, commands, text = probe(bad=blocks[5])
        check(rc == 0 and len(stats) == len(blocks) and stats[5] != 0 and not any(stats[:5] + stats[6:]),
              "a bad block in the middle of the row fails only its own inodes: %s %s" % (stats, text))
        rc, stats, commands, text = probe(bad=blocks[0])
        check(rc == 1 and "mount" in text and "Sanitizer" not in text, "the root's table block unreadable: the mount fails cleanly: %s" % text)
    print("ext2 readahead: %d checks, %d failed" % (checks, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
