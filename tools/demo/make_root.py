#!/usr/bin/env python3
"""Builds the guest root for the demo: the kernel and base disk of BUILD plus the host's own bash, coreutils, git and gcc
(copied with their shared libraries by the test kit's tree builder) on an ext2 image, into a directory the recorder can use.

    make_root.py BUILD OUT

OUT gets kernel.bin and disk.pristine.img (links). The image is cached under ~/.cache/coal-testkit/distro."""
import os
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "testkit"))

from testkit import distro_suite  # noqa: E402


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    build, out = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    img = distro_suite.image(os.path.join(build, "disk.img"), ("bash", "coreutils", "git", "gcc"), 200)
    os.makedirs(out, exist_ok=True)
    for name, src in (("kernel.bin", os.path.join(build, "kernel.bin")), ("disk.pristine.img", img)):
        dst = os.path.join(out, name)
        if os.path.lexists(dst):
            os.remove(dst)
        os.symlink(src, dst)
    print("guest root: %s (%d MiB)" % (os.path.join(out, "disk.pristine.img"), os.path.getsize(img) >> 20))


if __name__ == "__main__":
    main()
