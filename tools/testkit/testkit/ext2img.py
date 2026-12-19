"""The ext2 image tools of the build (src/CoalOS/scripts/mkext2.py) as a module, and the e2fsck gate for guest runs."""
import importlib.util
import os

_SCRIPT = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))),
                       "src", "CoalOS", "scripts", "mkext2.py")
_mod = None


def mkext2():
    global _mod
    if _mod is None:
        spec = importlib.util.spec_from_file_location("mkext2", _SCRIPT)
        _mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(_mod)
    return _mod


def counts(image):
    """None when the free counts of a cleanly shut down volume agree three ways, else what differs: the superblock's totals,
    the group descriptors, and a recount of the zero bits in the block and inode bitmaps. e2fsck -fn compares the last two
    but lets a wrong superblock total pass (it is only a summary to e2fsck); statfs and df show exactly these numbers."""
    import struct
    with open(image, "rb") as f:
        f.seek(1024)
        sb = f.read(1024)
        inodes, blocks, _, sb_free_b, sb_free_i, first, log_bs = struct.unpack_from("<7I", sb, 0)
        per_group, _, ino_per_group = struct.unpack_from("<3I", sb, 32)
        if struct.unpack_from("<H", sb, 56)[0] != 0xEF53 or not per_group or not ino_per_group:
            return "no ext2 superblock"
        bs = 1024 << log_bs
        ngroups = (blocks - first + per_group - 1) // per_group
        f.seek((first + 1) * bs)
        gdt = f.read(32 * ngroups)
        bad, gd_b, gd_i = [], 0, 0

        def zeros(block, nbits):
            f.seek(block * bs)
            bits = int.from_bytes(f.read((nbits + 7) // 8), "little") & ((1 << nbits) - 1)
            return nbits - bin(bits).count("1")

        for g in range(ngroups):
            bbm, ibm, _, free_b, free_i = struct.unpack_from("<3I2H", gdt, 32 * g)
            nblocks = min(per_group, blocks - first - g * per_group)
            seen_b, seen_i = zeros(bbm, nblocks), zeros(ibm, ino_per_group)
            if seen_b != free_b:
                bad.append("group %d: %d free blocks in the bitmap, descriptor says %d" % (g, seen_b, free_b))
            if seen_i != free_i:
                bad.append("group %d: %d free inodes in the bitmap, descriptor says %d" % (g, seen_i, free_i))
            gd_b, gd_i = gd_b + free_b, gd_i + free_i
        if gd_b != sb_free_b:
            bad.append("superblock says %d free blocks, the groups have %d" % (sb_free_b, gd_b))
        if gd_i != sb_free_i:
            bad.append("superblock says %d free inodes, the groups have %d" % (sb_free_i, gd_i))
    return "free counts disagree: " + " | ".join(bad[:6]) if bad else None


def check(image, clean=True):
    """None when e2fsck -fn finds nothing (and, if `clean`, the volume is marked clean and its free counts agree with
    its bitmaps, see counts()), else what is wrong."""
    m = mkext2()
    ok, text = m.fsck(image)
    if not ok:
        lines = [l for l in text.splitlines() if l and not l.startswith(("Pass ", "e2fsck "))]
        return "e2fsck -fn reports damage: " + " | ".join(lines[:6])
    state = m.state(image) if clean else "clean"
    if state != "clean":
        return "volume state after power-off is %r, not clean" % state
    return counts(image) if clean else None


def inject(image, files):
    """files: guest path -> bytes. Written through debugfs, no mount and no root needed."""
    import tempfile
    with tempfile.TemporaryDirectory(prefix="inject-") as d:
        paths = {}
        for i, (guest, data) in enumerate(sorted(files.items())):
            host = os.path.join(d, str(i))
            with open(host, "wb") as f:
                f.write(data)
            if data.startswith((b"\x7fELF", b"#!")):
                os.chmod(host, 0o755)                       # programs and scripts stay executable
            paths[guest] = host
        mkext2().inject(image, paths)


def rebuild(base, out, extra=None, **kw):
    """A new image with the files of `base` (and, if given, the tree `extra` copied over them), made again by
    mkext2.build: other size, block size, inode size or features (keyword arguments of build)."""
    import shutil
    import subprocess
    import tempfile
    m = mkext2()
    with tempfile.TemporaryDirectory(prefix="rebuild-") as t:
        stage = os.path.join(t, "root")
        os.mkdir(stage)
        subprocess.run([m.tool("debugfs"), "-R", "rdump / " + stage, base], check=True, capture_output=True)
        if extra:
            shutil.copytree(extra, stage, symlinks=True, dirs_exist_ok=True)
        m.build(stage, out, **kw)
    return out


def derived(base, name, **kw):
    """`rebuild` of `base`, cached next to the other test images by the content of `base`, the name and the options."""
    import fcntl
    import hashlib
    h = hashlib.sha256()
    with open(base, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    key = hashlib.sha256(("%s %s %r" % (h.hexdigest(), name, sorted(kw.items()))).encode()).hexdigest()[:16]
    cache = os.path.join(os.path.expanduser("~"), ".cache", "coal-testkit", "images")
    os.makedirs(cache, exist_ok=True)
    img = os.path.join(cache, "%s.img" % name)
    with open(img + ".lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if not (os.path.exists(img) and os.path.exists(img + ".key") and open(img + ".key").read() == key):
            rebuild(base, img, **kw)
            with open(img + ".key", "w") as f:
                f.write(key)
    return img
