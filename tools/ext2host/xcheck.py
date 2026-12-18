#!/usr/bin/env python3
"""Cross-check of the ext2 driver against e2fsprogs, in both directions.

  written by Coal, read by e2fsprogs: a guest creates a seeded tree (ext2_walk gen) and lists it; after power-off
      debugfs rdump copies the tree out of the disk image and the host lists it the same way;
  written by e2fsprogs, read by Coal: trees built with mke2fs -d on images with other block sizes, inode sizes and
      feature sets (mke2fs's defaults: dir_index, ext_attr, resize_inode) are listed by a guest (ext2_walk list).
The two listings must be equal. The image must also pass e2fsck -fn (the guest run does that itself).

usage: xcheck.py --build DIR
"""
import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "tools", "testkit"))
from testkit import ext2img, qemu  # noqa: E402

CASES = (("1024", "128", "^resize_inode,^dir_index,^ext_attr"), ("1024", "256", ""), ("2048", "256", ""), ("4096", "128", ""),
         ("4096", "256", "^sparse_super,^resize_inode"))


def fnv(data):
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xffffffff
    return h


def listing(root):
    """The lines ext2_walk prints for the tree below root (permission bits above 0777 are left out: rdump drops them)."""
    out = []
    for dirpath, dirs, files in os.walk(root):
        for name in dirs + files:
            full = os.path.join(dirpath, name)
            rel = os.path.relpath(full, root)
            if rel == "lost+found":
                continue
            st = os.lstat(full)
            if os.path.islink(full):
                out.append("P %s l - - %s" % (rel, os.readlink(full)))
            elif os.path.isdir(full):
                out.append("P %s d %o - -" % (rel, st.st_mode & 0o777))
            else:
                with open(full, "rb") as f:
                    data = f.read()
                out.append("P %s f %o %d %08x" % (rel, st.st_mode & 0o777, len(data), fnv(data)))
    return sorted(out)


def guest_lines(serial):
    """The listing lines of the guest, with the same permission mask as listing()."""
    out = []
    for l in serial.splitlines():
        w = l.split()
        if l.startswith("P ") and len(w) >= 5:
            if w[2] in "df":
                w[3] = "%o" % (int(w[3], 8) & 0o777)
            out.append(" ".join(w))
    return sorted(out)


def make_tree(root, seed):
    """A tree with every kind of entry the reader has to handle."""
    rnd = random.Random(seed)
    os.makedirs(root + "/dir/sub", exist_ok=True)
    for i, size in enumerate((0, 1, 700, 1023, 1024, 4097, 12 * 1024, 12 * 1024 + 1, 70000, 300000, 1100000)):
        with open("%s/dir/f%d" % (root, i), "wb") as f:
            f.write(bytes(rnd.randrange(256) for _ in range(min(size, 4096))) * (size // 4096 + 1))
            f.truncate(size)
        os.chmod("%s/dir/f%d" % (root, i), rnd.choice((0o644, 0o600, 0o755, 0o4755)))
    with open(root + "/sparse", "wb") as f:                          # holes at several indirection levels
        for off in (0, 11 * 1024 + 5, 300 * 1024, 70 * 1024 * 1024):
            f.seek(off)
            f.write(b"data%d" % off)
    os.makedirs(root + "/many")
    for i in range(400):                                             # more than a few directory blocks
        with open("%s/many/entry_with_a_longish_name_%04d" % (root, i), "wb") as f:
            f.write(b"x" * (i % 9))
    with open(root + "/many/" + "n" * 255, "wb") as f:
        f.write(b"long")
    os.symlink("dir/f3", root + "/fast")
    os.symlink("a" * 200, root + "/slow")
    os.link(root + "/dir/f4", root + "/hard")


def run(build, disk, argv, files=None, keep=False, cmdline=()):
    spec = qemu.GuestSpec(argv=argv, budget_s=300, memory_mb=128, files=files or {}, cmdline=list(cmdline))
    return qemu.run_guest(spec, os.path.join(build, "kernel.bin"), disk, 1, keep=keep)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    a = ap.parse_args()
    base = os.path.join(a.build, "disk.pristine.img")
    checks = failed = 0

    def check(ok, what, detail=""):
        nonlocal checks, failed
        checks += 1
        if not ok:
            failed += 1
            print("FAIL %s %s" % (what, detail[-600:]))

    with tempfile.TemporaryDirectory(prefix="xcheck-") as tmp:
        # The second run has a dentry cache of 16 names and no flush thread: every file's inode has left memory long
        # before the one sync at power-off, which must still find and write the pages those files left in the cache.
        for label, cmdline in (("", ()), (" (inodes evicted before the sync)", ("coal.dcache=16", "coal.flush=0"))):
            res = run(a.build, base, ["/usr/bin/ext2_walk", "gen", "/var/xc", "7"], keep=True, cmdline=cmdline)
            check(res.verdict == "PASS", "guest writes the tree" + label, res.detail + res.serial[-500:])
            out = os.path.join(tmp, "rd")
            shutil.rmtree(out, ignore_errors=True)
            os.mkdir(out)
            subprocess.run([ext2img.mkext2().tool("debugfs"), "-R", "rdump /var/xc " + out, res.disk], capture_output=True, check=True)
            got, want = listing(os.path.join(out, "xc")), guest_lines(res.serial)
            check(len(want) > 300, "the guest listed the tree (%d entries)%s" % (len(want), label))
            check(got == want, "debugfs reads back what Coal wrote" + label,
                  "first difference: %s" % (next(((x, y) for x, y in zip(got, want) if x != y), (len(got), len(want))),))
            check(ext2img.check(res.disk) is None, "e2fsck -fn is clean after Coal wrote the tree" + label)
        for bs, isz, feat in CASES:
            extra = os.path.join(tmp, "extra")
            shutil.rmtree(extra, ignore_errors=True)
            make_tree(os.path.join(extra, "xc"), 3)
            img = os.path.join(tmp, "host.img")
            ext2img.rebuild(base, img, extra, size_mib=160, block_size=int(bs), inode_size=int(isz), features=feat)
            rd = os.path.join(tmp, "rd2")
            shutil.rmtree(rd, ignore_errors=True)
            os.mkdir(rd)
            subprocess.run([ext2img.mkext2().tool("debugfs"), "-R", "rdump /xc " + rd, img], capture_output=True, check=True)
            want = listing(os.path.join(rd, "xc"))                    # e2fsprogs' view of the same image
            res = run(a.build, img, ["/usr/bin/ext2_walk", "list", "/xc"])
            label = "bs=%s inode=%s features=%s" % (bs, isz, feat or "default")
            got = guest_lines(res.serial)
            check(res.verdict == "PASS", "Coal boots " + label, res.detail + res.serial[-400:])
            check(got == want, "Coal reads the mke2fs image like debugfs does (%d entries) %s" % (len(want), label),
                  "first difference: %s" % (next(((x, y) for x, y in zip(got, want) if x != y), (len(got), len(want))),))
    print("xcheck: %d checks, %d failed" % (checks, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
