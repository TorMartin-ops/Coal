#!/usr/bin/env python3
"""Builds the ext2 root image of Coal OS on the host without root privileges, and edits images afterwards.

    mkext2.py build --tree DIR | --from-fat IMG --out IMG [--size-mib N] [--block-size B] [--inode-size S]
    mkext2.py inject IMG GUEST_PATH=HOST_FILE ...
    mkext2.py check IMG

The image is made by `mke2fs -d` from a staged tree, then every inode is set to root:root with the build epoch as its
times and a mode taken from a fixed policy (the staged files carry whatever the host gave them). UUID, hash seed,
volume label and all time stamps are fixed, so the same inputs give the same image byte for byte. A built image is
checked with `e2fsck -fn`; any finding fails the build. Needs e2fsprogs (mke2fs, debugfs, e2fsck) and, for
--from-fat, mtools.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile

EPOCH = 1767225600                                   # 2026-01-01T00:00:00Z
UUID = "c0a1c0a1-0000-4000-8000-000000000001"
HASH_SEED = "c0a1c0a1-0000-4000-8000-000000000002"
LABEL = "coal"
EXEC_DIRS = ("bin", "sbin", "usr/bin", "usr/sbin", "usr/local/bin")
DIR_MODES = {"tmp": 0o1777, "root": 0o700, "var/tmp": 0o1777}
# Features of the driver: no resize_inode (nothing here resizes) and no dir_index (the driver keeps directories as
# plain lists). ext_attr stays on: extended attributes live in one block per inode.
FEATURES = "^resize_inode,^dir_index"


def tool(name):
    path = shutil.which(name) or shutil.which(name, path="/usr/sbin:/sbin:/usr/local/sbin")
    if not path:
        sys.exit("mkext2: %s not found (install e2fsprogs)" % name)
    return path


def env():
    e = dict(os.environ, SOURCE_DATE_EPOCH=str(EPOCH), E2FSPROGS_FAKE_TIME=str(EPOCH), TZ="UTC")
    e.pop("MKE2FS_CONFIG", None)
    return e


def mode_for(rel, is_dir):
    if is_dir:
        return DIR_MODES.get(rel, 0o755)
    parent = os.path.dirname(rel)
    return 0o755 if any(parent == d or parent.startswith(d + "/") for d in EXEC_DIRS) or rel.endswith(".sh") else 0o644


def stage_from_fat(fat, stage):
    subprocess.run(["mcopy", "-s", "-n", "-i", fat, "::/", stage], check=True)


def walk(stage):
    """(relative path, is_dir) for everything below stage, sorted so that the order never depends on the host."""
    out = []
    for root, dirs, files in os.walk(stage):
        dirs.sort()
        for name in sorted(dirs + files):
            full = os.path.join(root, name)
            out.append((os.path.relpath(full, stage), os.path.isdir(full) and not os.path.islink(full)))
    return sorted(out)


# debugfs reads its script line by line into a buffer of BUFSIZ bytes: what does not fit is read as the next command.
LINE_MAX = 8000


def quoted(path):
    """One argument of a debugfs command. A quote is doubled inside quotes; nothing encodes a control character (a newline
    starts the next command, and debugfs has commands that write host files), so such a path is a ValueError."""
    if any(ord(c) < 0x20 or ord(c) == 0x7f for c in path):
        raise ValueError("control character in the path %r" % path)
    return '"%s"' % path.replace('"', '""')


def check_guest_path(path):
    """ValueError unless `path` can name a file to put into an image: absolute, in its shortest form, no control characters."""
    quoted(path)
    if not path.startswith("/") or path == "/" or path.startswith("//") or os.path.normpath(path) != path:
        raise ValueError("not an absolute path in its shortest form: %r" % path)


def debugfs(image, lines, write=True):
    """Runs the commands `lines`, one each. Paths in them have gone through quoted()."""
    for line in lines:
        if "\n" in line or "\r" in line or len(line.encode("utf-8", "surrogateescape")) > LINE_MAX:
            raise ValueError("not one debugfs command: %r" % line[:200])
    cmd = [tool("debugfs")] + (["-w"] if write else []) + ["-f", "-", image]
    return subprocess.run(cmd, input="".join(line + "\n" for line in lines), capture_output=True, text=True, errors="surrogateescape", env=env())


def fsck(image):
    """Returns (ok, output) of `e2fsck -fn`."""
    r = subprocess.run([tool("e2fsck"), "-fn", image], capture_output=True, text=True, env=env())
    return r.returncode == 0, r.stdout + r.stderr


def state(image):
    """The superblock's "Filesystem state" words (clean, not clean, with errors)."""
    r = subprocess.run([tool("dumpe2fs"), "-h", image], capture_output=True, text=True, env=env())
    for line in r.stdout.splitlines():
        if line.startswith("Filesystem state:"):
            return line.split(":", 1)[1].strip()
    return "unknown"


def build(tree, out, size_mib=256, block_size=4096, inode_size=256, inode_ratio=8192, features=FEATURES):
    tmp = tempfile.mkdtemp(prefix="mkext2-")
    stage = os.path.join(tmp, "root")
    try:
        if os.path.isfile(tree):
            os.makedirs(stage)
            stage_from_fat(tree, stage)
        else:
            shutil.copytree(tree, stage, symlinks=True)
        entries = walk(stage)
        keep_exec = not os.path.isfile(tree)                 # a FAT image has no mode bits; a directory tree does
        for rel, is_dir in entries:
            full = os.path.join(stage, rel)
            if not os.path.islink(full):
                mode = mode_for(rel, is_dir)
                if keep_exec and not is_dir and os.stat(full).st_mode & 0o111:
                    mode = 0o755
                os.chmod(full, mode)
        if os.path.exists(out):
            os.unlink(out)
        with open(out, "wb") as f:
            f.truncate(size_mib << 20)                       # sparse
        cmd = [tool("mke2fs"), "-q", "-F", "-t", "ext2", "-b", str(block_size), "-I", str(inode_size), "-i", str(inode_ratio),
               "-U", UUID, "-L", LABEL] + (["-O", features] if features else []) + ["-E",
               "hash_seed=%s,root_owner=0:0,lazy_itable_init=0,nodiscard" % HASH_SEED, "-d", stage, out]
        r = subprocess.run(cmd, capture_output=True, text=True, env=env())
        if r.returncode:
            sys.exit("mkext2: mke2fs failed:\n" + r.stderr)
        lines = ["set_current_time %d" % EPOCH]
        for rel, _ in [("", True)] + entries:
            p = quoted("/" + rel)
            lines += ["sif %s uid 0" % p, "sif %s gid 0" % p]
            lines += ["sif %s %s @%d" % (p, t, EPOCH) for t in ("atime", "mtime", "ctime", "crtime")]
        r = debugfs(out, lines)
        if "set_inode_field" in r.stderr and "not" in r.stderr.lower():
            sys.exit("mkext2: debugfs failed:\n" + r.stderr)
        ok, text = fsck(out)
        if not ok:
            sys.exit("mkext2: the new image is inconsistent:\n" + text)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def inject(image, files):
    """Copies host files into the image: files maps a guest path to a host path. Parents are created (0755, root).
    ValueError, with nothing written, for a guest path that check_guest_path refuses."""
    lines, made = [], set()
    for guest in sorted(files):
        check_guest_path(guest)
        q = quoted(guest)
        parts = guest.strip("/").split("/")
        for k in range(1, len(parts)):
            d = "/" + "/".join(parts[:k])
            if d not in made:
                made.add(d)
                lines.append("mkdir " + quoted(d))
        lines.append("rm " + q)
        lines.append("write %s %s" % (quoted(files[guest]), q))
        mode = 0o755 if os.stat(files[guest]).st_mode & 0o111 else mode_for(guest.strip("/"), False)
        lines.append("sif %s mode 0100%o" % (q, mode))
        lines.append("sif %s uid 0" % q)
        lines.append("sif %s gid 0" % q)
    r = debugfs(image, lines)
    if r.returncode:
        raise RuntimeError("debugfs failed: " + r.stderr)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build")
    g = b.add_mutually_exclusive_group(required=True)
    g.add_argument("--tree")
    g.add_argument("--from-fat")
    b.add_argument("--out", required=True)
    b.add_argument("--size-mib", type=int, default=256)
    b.add_argument("--block-size", type=int, default=4096)
    b.add_argument("--inode-size", type=int, default=256)
    b.add_argument("--features", default=FEATURES, help="mke2fs -O list (default: the driver's own set; empty: mke2fs's defaults)")
    i = sub.add_parser("inject")
    i.add_argument("image")
    i.add_argument("files", nargs="+", help="GUEST_PATH=HOST_FILE")
    c = sub.add_parser("check")
    c.add_argument("image")
    a = ap.parse_args()
    if a.cmd == "build":
        build(a.tree or a.from_fat, a.out, a.size_mib, a.block_size, a.inode_size, features=a.features)
    elif a.cmd == "inject":
        inject(a.image, dict(f.split("=", 1) for f in a.files))
    else:
        ok, text = fsck(a.image)
        print(text, end="")
        sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
