"""Power-cut replay for ext2 images: parse a blklogwrites log, rebuild the disk as it would be after a cut, check it.

A cut is a position in the write log (a prefix of the writes) plus, in `reorder` mode, a random subset of the writes
since the last flush, applied in random order: what a drive with a volatile write cache may leave behind. The
workload's markers (see src/CoalOS/userspace/tests/ext2_crash_workload.h) tell which rounds were durable at a cut.
"""
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "src", "CoalOS", "scripts"))
import mkext2  # noqa: E402

MAGIC = 0x6a736677736872
FLUSH, FUA, DISCARD, MARK = 1, 2, 4, 8
SECTOR = 512
MARK_RE = re.compile(rb"@@COALMARK@@ (\d{8})")


@dataclass
class Entry:
    sector: int
    nsec: int
    flags: int
    data_at: int            # offset of the data in the log file


def parse_log(path):
    """The entries of a blklogwrites log, in order, and the log's sector size."""
    entries = []
    with open(path, "rb") as f:
        sup = f.read(32)
        magic, version, nr, sz = struct.unpack("<QQQI", sup[:28])
        if magic != MAGIC or version != 1:
            raise ValueError("%s is not a blklogwrites log" % path)
        pos = sz
        for _ in range(nr):
            f.seek(pos)
            sector, nsec, flags, extra = struct.unpack("<QQII", f.read(24))
            entries.append(Entry(sector, nsec, flags, pos + sz))
            pos += sz * (1 + (nsec * SECTOR + sz - 1) // sz + (extra + sz - 1) // sz)
    return entries, sz


def marks_of(path, entries):
    """round -> index of the first log entry that carries that round's marker."""
    out = {}
    with open(path, "rb") as f:
        for i, e in enumerate(entries):
            if e.flags & FLUSH or not e.nsec:
                continue
            f.seek(e.data_at)
            for m in MARK_RE.finditer(f.read(e.nsec * SECTOR)):
                out.setdefault(int(m.group(1)), i)
    return out


def durable_round(marks, upto, subset=()):
    """Highest round whose fsyncs are known to have returned when the first `upto` entries and the `subset` are on the
    disk: a marker is written only after the fsyncs of the round before it, wherever the drive put it."""
    seen = [r for r, i in marks.items() if i < upto or i in subset]
    return max(seen) - 1 if seen else -1


# ---- the oracle -------------------------------------------------------------------------------------------------

def parse_events(text):
    """[(kind, round, args)] from the workload's output lines."""
    out = []
    for line in text.splitlines():
        p = line.split()
        if len(p) >= 2 and p[0] in "CTUMD" and p[1].isdigit():
            out.append((p[0], int(p[1]), p[2:]))
    return out


def states_by_path(events):
    """(path -> [(round, state, file)], file -> [(round, state)]).

    A state is '-' (absent), 'len:crc' or 'len:crc@k' (see ext2_verify_core.h). Renames carry a file from one name to
    the next; the second list is what happened to the file itself, whatever it was called at the time."""
    hist, files, cur, name_of, nfiles = {}, {}, {}, {}, 0
    for kind, r, a in events:
        if kind == "C":
            nfiles += 1
            name_of[a[0]] = nfiles
            cur[a[0]] = "%s:%s" % (a[1], a[2])
            files[nfiles] = [(-1, "-"), (r, "g:%s:%s:%s" % (a[3], a[1], a[1])) if len(a) > 3 else (r, cur[a[0]]), (r, cur[a[0]])]
            hist.setdefault(a[0], [(-1, "-", 0)]).append((r, cur[a[0]], nfiles))
        elif kind == "T":
            f = name_of[a[0]]
            for _, earlier in list(files[f]):                       # shrinking: any older size may show with a changed tail
                old_len = earlier.split(":")[0]
                if "@" not in earlier and old_len.isdigit() and int(old_len) > int(a[1]):
                    files[f].append((r, "%s:%s@%s" % (old_len, a[2], a[1])))
                    hist[a[0]].append((r, files[f][-1][1], f))
            cur[a[0]] = "%s:%s" % (a[1], a[2])
            files[f].append((r, cur[a[0]]))
            hist[a[0]].append((r, cur[a[0]], f))
        elif kind == "U":
            f = name_of.pop(a[0])
            cur[a[0]] = "-"
            hist[a[0]].append((r, "-", 0))
        elif kind == "M":
            src, dst = a
            f = name_of.pop(src)
            name_of[dst] = f
            hist.setdefault(dst, [(-1, "-", 0)]).append((r, cur[src], f))
            hist[src].append((r, "-", 0))
            cur[dst], cur[src] = cur[src], "-"
    return hist, files


def states_at(hist, path, g):
    """The durable state of a path when rounds <= g are on the disk."""
    h = hist.get(path, [(-1, "-", 0)])
    return [st for r, st, _ in h if r <= g][-1]


def manifest_for(events, g, blk=0):
    """The manifest text for a disk on which rounds <= g are durable and later rounds may or may not have landed.

    blk is the block size of the image.
    A file's inode and the directory entries that name it reach the disk independently, so a name that is waiting for
    its rename may already show what happened to the file under its new name: every state the file went through
    after round g is allowed under every name it had."""
    hist, files = states_by_path(events)
    lines = []
    for path in sorted(hist):
        h = hist[path]
        k = max((i for i, (r, _, _) in enumerate(h) if r <= g), default=0)
        allowed = []
        for _, st, f in h[k:]:
            for cand in [st] + ([s for r, s in files[f] if r > g] + [[s for r, s in files[f] if r <= g][-1]] if f else []):
                if cand.startswith("g:"):
                    cand += ":%d" % blk                 # e2fsck may round the size up to this (ext2_verify_core.h)
                if cand not in allowed:
                    allowed.append(cand)
        lines.append("F %s %s" % (path, " ".join(allowed)))
    chains = {}                     # a file that was durable at g -> the names it may have by now
    where = {}                      # current name -> chain key
    for kind, r, a in events:
        if r <= g:
            continue
        if kind == "M":
            src, dst = a
            if src not in where and states_at(hist, src, g) != "-":
                chains[src] = [src]
                where[src] = src
            if src in where:
                chains[where[src]].append(dst)
                where[dst] = where.pop(src)
        elif kind == "U" and a[0] in where:
            chains.pop(where.pop(a[0]), None)               # unlinked later: it may be gone for good
    for names in chains.values():
        lines.append("R " + " ".join(names))
    return "\n".join(lines) + "\n"


# ---- the image ---------------------------------------------------------------------------------------------------

STALE = b"@@COALSTALE@@!!!"             # VF_STALE of ext2_verify_core.h


def block_size(image):
    with open(image, "rb") as f:
        f.seek(1024 + 24)
        return 1024 << struct.unpack("<I", f.read(4))[0]


def poison_free(image, per_group):
    """Fills the first per_group free blocks of every group with STALE; returns (the marked blocks, all free blocks).

    On a fresh image a block that was never written reads as zeros, which a file may legitimately contain, so a
    file that was handed a block before its data reached the disk would go unnoticed. With the mark in the free
    blocks it reads as the mark. (Not all free blocks: the suite copies the image for every cut, and a full one is
    256 MiB of data instead of holes. crash.py fails when the workload writes a free block that has no mark.)"""
    done, free = set(), set()
    with open(image, "r+b") as f:
        f.seek(1024)
        sb = f.read(1024)
        blocks, first = struct.unpack_from("<I", sb, 4)[0], struct.unpack_from("<I", sb, 20)[0]
        bs = 1024 << struct.unpack_from("<I", sb, 24)[0]
        bpg = struct.unpack_from("<I", sb, 32)[0]
        ngroups = (blocks - first + bpg - 1) // bpg
        f.seek((first + 1) * bs)
        gdt = f.read(32 * ngroups)
        fill = STALE * (bs // len(STALE))
        for g in range(ngroups):
            f.seek(struct.unpack_from("<I", gdt, 32 * g)[0] * bs)
            bitmap = f.read(bs)
            n = 0
            for k in range(min(bpg, blocks - first - g * bpg)):
                if bitmap[k >> 3] >> (k & 7) & 1:
                    continue
                b = first + g * bpg + k
                free.add(b)
                if n < per_group:
                    f.seek(b * bs)
                    f.write(fill)
                    done.add(b)
                    n += 1
    return done, free


# ---- e2fsck classes ---------------------------------------------------------------------------------------------

# Damage a power cut leaves behind on ext2 without a journal although every write is ordered sensibly: counters and
# bitmaps that lag behind, inodes nobody links yet or any more, link counts that are not final.
LEAK = [
    r"^Free blocks count wrong", r"^Free inodes count wrong", r"^Block bitmap differences", r"^Inode bitmap differences",
    r"^Directories count wrong", r"^Unattached (zero-length )?inode", r"^Inode \d+ ref count is \d+, should be \d+",
    r"^Inode \d+ was part of the orphaned inode list", r"^Deleted inode \d+ has zero dtime", r"^Connect to /lost\+found",
    r"^Inode \d+ is in use, but has dtime set", r"^Inode \d+ \(.*\) has invalid mode",
    r"^Free (blocks|inodes) count wrong for group", r"^Padding at end of (inode|block) bitmap is not set",
    r"^Setting free (blocks|inodes) count", r"^Unconnected directory inode", r"^'\.\.' in .* is .*, should be",
]
# Repairable, but an implementation that orders its writes avoids them when it can: a name without its inode, sizes
# that disagree with the blocks.
ORDER = [
    r"^Entry '.*' in .* has deleted/unused inode", r"^Inode \d+, i_blocks is \d+, should be \d+", r"^Inode \d+, end of extent",
    r"^Inode \d+ has (a )?bad (extra )?size", r"^Inode \d+, i_size is \d+, should be \d+",
    r"has an incorrect filetype",
]
# Never acceptable: two files on one block, pointers outside the file system, directory structure damage.
FATAL = [
    r"^Multiply-claimed block", r"^Running additional passes to resolve blocks claimed by more than one inode",
    r"has illegal block", r"^Illegal block", r"^Directory inode \d+, block #\d+, offset \d+: directory corrupted",
    r"^Entry '.*' in .* has bad inode number", r"^Root inode is not a directory", r"^The filesystem has", r"^Superblock",
    r"^Group descriptors look bad", r"has rec_len",
]


NOISE = re.compile(r"^(Pass \d|e2fsck \d|coal: \d|\s*$|.*Fix\? no$|.*WARNING: Filesystem still has errors)")


def classify(text):
    """(leak, order, fatal) lists of the lines of an e2fsck -fn report by class; unknown lines count as fatal."""
    out = ([], [], [])
    for line in text.splitlines():
        if NOISE.match(line):
            continue
        for i, pats in ((2, FATAL), (1, ORDER), (0, LEAK)):
            if any(re.search(p, line) for p in pats):
                out[i].append(line)
                break
        else:
            out[2].append(line)
    return out


def e2fsck(image, mode):
    """(exit status, output) of e2fsck -f<mode>; mode is 'n' (look) or 'y' (repair)."""
    r = subprocess.run([mkext2.tool("e2fsck"), "-f" + mode, image], capture_output=True, text=True, env=mkext2.env())
    return r.returncode, r.stdout + r.stderr


# ---- cuts -------------------------------------------------------------------------------------------------------

@dataclass
class Cut:
    upto: int                                   # entries [0, upto) are on the disk
    subset: list = field(default_factory=list)  # reorder mode: extra entries, in the order they land


def pick_cuts(entries, seed, count, mode):
    """Seeded cut points: just after each of a spread of flushes, and random ones in between."""
    rng = random.Random(seed)
    n = len(entries)
    flushes = [i + 1 for i, e in enumerate(entries) if e.flags & FLUSH]
    points = set(rng.sample(flushes, min(len(flushes), count // 3)))
    points |= {rng.randrange(1, n + 1) for _ in range(count - len(points))}
    points.add(n)
    cuts = []
    for p in sorted(points):
        c = Cut(p)
        if mode == "reorder":
            last = max((i + 1 for i in range(p) if entries[i].flags & FLUSH), default=0)
            c.upto = last
            nxt = next((i for i in range(last, n) if entries[i].flags & FLUSH), n)
            pend = [i for i in range(last, nxt)]                # the writes the next flush would have made durable
            c.subset = [i for i in rng.sample(pend, len(pend)) if rng.random() < 0.6]
        cuts.append(c)
    return cuts


def apply(image, log, entries, lo, hi, idx=None):
    """Writes the entries lo..hi (or the listed indexes) of the log to the image."""
    with open(image, "r+b") as img, open(log, "rb") as lf:
        for i in (range(lo, hi) if idx is None else idx):
            e = entries[i]
            if e.flags & FLUSH or not e.nsec:
                continue
            lf.seek(e.data_at)
            img.seek(e.sector * SECTOR)
            img.write(lf.read(e.nsec * SECTOR))


def copy(src, dst):
    subprocess.run(["cp", "--sparse=always", src, dst], check=True)
