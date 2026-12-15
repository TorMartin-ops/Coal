#!/usr/bin/env python3
"""The ext2 driver reads hostile attribute blocks safely (user-space harness, ASAN/UBSAN).

Two images made by mke2fs and debugfs, with the file's attribute block then rewritten:
- an entry in the security. namespace with a 255-byte name: the longest name the format allows must fit the driver's buffer;
- an entry whose value offset plus size wraps in 32 bits: it must be refused, not handed on with a 4 GiB length.

usage: xattr_bounds.py [--harness DIR]
"""
import argparse
import os
import re
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
BS = 1024
EA_MAGIC = 0xEA020000


def make_image(tmp, name):
    img = os.path.join(tmp, name + ".img")
    subprocess.run(["truncate", "-s", "8M", img], check=True)
    subprocess.run(["mke2fs", "-q", "-t", "ext2", "-b", str(BS), "-I", "128", "-O", "ext_attr", img], check=True, capture_output=True)
    src = os.path.join(tmp, "src")
    with open(src, "w") as f:
        f.write("x")
    for cmd in ("write %s f" % src, "ea_set f user.a 1234"):
        subprocess.run(["debugfs", "-w", "-R", cmd, img], check=True, capture_output=True)
    out = subprocess.run(["debugfs", "-R", "stat f", img], check=True, capture_output=True, text=True).stdout
    m = re.search(r"File ACL: (\d+)", out)
    if not m or int(m.group(1)) == 0:
        raise SystemExit("debugfs did not put the attribute in a block:\n" + out)
    return img, int(m.group(1))


def write_block(img, blk, entries):
    """entries: (name_index, name bytes, value_offs, value_size)"""
    b = bytearray(BS)
    struct.pack_into("<IIII", b, 0, EA_MAGIC, 1, 1, 0)
    off = 32
    for index, name, voffs, vsize in entries:
        struct.pack_into("<BBHIII", b, off, len(name), index, voffs, 0, vsize, 0)
        b[off + 16:off + 16 + len(name)] = name
        off += 16 + ((len(name) + 3) & ~3)
    b[BS - 8:BS] = b"VALUE..."
    with open(img, "r+b") as f:
        f.seek(blk * BS)
        f.write(bytes(b))


def probe(harness, img):
    r = subprocess.run([os.path.join(harness, "ext2xattr"), img, "/f"], capture_output=True, text=True,
                       env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
    m = re.search(r"stat (-?\d+) loads (\d+) max_len (\d+)", r.stdout)
    return r.returncode, m, (r.stdout + r.stderr)[-1500:]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--harness", default=None)
    a = ap.parse_args()
    checks = failed = 0
    with tempfile.TemporaryDirectory(prefix="ext2xattr-") as tmp:
        harness = a.harness or os.path.join(tmp, "harness")
        if not a.harness:
            subprocess.run(["sh", os.path.join(HERE, "build.sh"), harness], check=True)

        def check(ok, what, detail=""):
            nonlocal checks, failed
            checks += 1
            if not ok:
                failed += 1
                print("FAIL %s %s" % (what, detail))

        img, blk = make_image(tmp, "plain")
        rc, m, text = probe(harness, img)                   # the image as debugfs left it: one attribute of 4 bytes
        check(rc == 0 and m and m.group(1) == "0" and m.group(2) == "1" and m.group(3) == "4", "plain attribute", text)

        img, blk = make_image(tmp, "longname")
        write_block(img, blk, [(6, b"n" * 255, BS - 8, 8)])  # security. + 255 bytes: the longest name
        rc, m, text = probe(harness, img)
        check(rc == 0 and m and m.group(1) == "0" and m.group(2) == "1", "255-byte name in security.", text)

        img, blk = make_image(tmp, "wrap")
        write_block(img, blk, [(1, b"a", 16, 0xFFFFFFF8)])   # 16 + 0xFFFFFFF8 wraps to 8, inside the block
        rc, m, text = probe(harness, img)
        check(rc == 0 and m and m.group(1) == "0" and int(m.group(3)) <= BS, "value offset + size wraps", text)
    print("ext2 xattr_bounds: %d checks, %d failed" % (checks, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
