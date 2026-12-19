#!/usr/bin/env python3
"""Prints the block writes of a crash-suite write log with the ext2 structure each block is.

usage: trace.py PRISTINE.img LOG [--around N] [--span K] [--ino I]
For every log entry: index, block range, and what the blocks are (superblock, group descriptors, a bitmap, inode-table
block with the inodes in it that changed and their size/i_blocks, an indirect block of inode I with how many pointers
it holds, data of inode I at logical block L, a directory block). Ownership of data and indirect blocks is taken from
the image with the whole log applied and, where that does not know the block, from the image as it was at that entry.
A flush prints as a line of dashes. Read-only: works on temporary copies.
"""
import argparse
import os
import struct
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import replay  # noqa: E402


class Fs:
    def __init__(self, path):
        self.f = open(path, "rb")
        sb = self.rd(1024, 1024)
        self.inodes, self.blocks = struct.unpack_from("<II", sb, 0)
        self.first_data = struct.unpack_from("<I", sb, 20)[0]
        self.bs = 1024 << struct.unpack_from("<I", sb, 24)[0]
        self.bpg, _, self.ipg = struct.unpack_from("<III", sb, 32)
        self.isize = struct.unpack_from("<H", sb, 88)[0] if struct.unpack_from("<I", sb, 76)[0] else 128
        self.ngroups = (self.blocks - self.first_data + self.bpg - 1) // self.bpg
        gdt = self.rd((self.first_data + 1) * self.bs, 32 * self.ngroups)
        self.groups = [struct.unpack_from("<III", gdt, 32 * g) for g in range(self.ngroups)]
        self.itb = (self.ipg * self.isize + self.bs - 1) // self.bs

    def rd(self, off, n):
        self.f.seek(off)
        return self.f.read(n)

    def block(self, b):
        return self.rd(b * self.bs, self.bs)

    def inode(self, ino):
        g, k = divmod(ino - 1, self.ipg)
        raw = self.rd(self.groups[g][2] * self.bs + k * self.isize, 128)
        mode, _, size = struct.unpack_from("<HHI", raw, 0)
        links = struct.unpack_from("<H", raw, 26)[0]
        iblocks = struct.unpack_from("<I", raw, 28)[0]
        return dict(mode=mode, size=size, links=links, iblocks=iblocks, blk=struct.unpack_from("<15I", raw, 40),
                    dtime=struct.unpack_from("<I", raw, 20)[0])

    def static(self, b):
        """Name of a block of the fixed layout, or None."""
        if b == self.first_data:
            return "superblock"
        if b == self.first_data + 1:
            return "group descriptors"
        for g, (bb, ib, it) in enumerate(self.groups):
            if b == bb:
                return "block bitmap g%d" % g
            if b == ib:
                return "inode bitmap g%d" % g
            if it <= b < it + self.itb:
                first = g * self.ipg + (b - it) * (self.bs // self.isize) + 1
                return "inode table g%d inodes %d-%d" % (g, first, first + self.bs // self.isize - 1)
        return None

    def owners(self):
        """block -> text for every block some live inode maps."""
        out = {}
        apb = self.bs // 4
        for ino in range(1, self.inodes + 1):
            i = self.inode(ino)
            fmt = i["mode"] & 0o170000
            if not i["links"] or fmt not in (0o100000, 0o040000) or not i["iblocks"]:
                continue
            kind = "dir" if fmt == 0o040000 else "data"
            for l, b in enumerate(i["blk"][:12]):
                if b:
                    out[b] = "%s ino %d lblk %d" % (kind, ino, l)
            ind = i["blk"][12]
            if ind and ind < self.blocks:
                ptrs = [p for p in struct.unpack("<%dI" % apb, self.block(ind))]
                out[ind] = "INDIRECT ino %d" % ino
                for l, b in enumerate(ptrs):
                    if b:
                        out[b] = "%s ino %d lblk %d" % (kind, ino, 12 + l)
            if i["blk"][13]:
                out[i["blk"][13]] = "DOUBLE-INDIRECT ino %d" % ino
        return out


def describe_itable(old, new, fs, b):
    g = next(g for g, (_, _, it) in enumerate(fs.groups) if it <= b < it + fs.itb)
    first = g * fs.ipg + (b - fs.groups[g][2]) * (fs.bs // fs.isize) + 1
    out = []
    for k in range(fs.bs // fs.isize):
        o, n = old[k * fs.isize:k * fs.isize + 128], new[k * fs.isize:k * fs.isize + 128]
        if o != n:
            size, = struct.unpack_from("<I", n, 4)
            iblocks, = struct.unpack_from("<I", n, 28)
            links, = struct.unpack_from("<H", n, 26)
            out.append("ino %d size %d i_blocks %d links %d ind %d" % (first + k, size, iblocks, links, struct.unpack_from("<I", n, 40 + 48)[0]))
    return "; ".join(out) or "no inode changed"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("pristine")
    ap.add_argument("log")
    ap.add_argument("--around", type=int, default=None, help="print only the entries near this index")
    ap.add_argument("--span", type=int, default=30)
    ap.add_argument("--ino", type=int, default=None, help="print only entries that touch this inode")
    a = ap.parse_args()
    entries, _ = replay.parse_log(a.log)
    with tempfile.TemporaryDirectory(prefix="ext2trace-") as tmp:
        final, run = os.path.join(tmp, "final.img"), os.path.join(tmp, "run.img")
        replay.copy(a.pristine, final)
        replay.apply(final, a.log, entries, 0, len(entries))
        fs_final = Fs(final)
        own_final = fs_final.owners()
        replay.copy(a.pristine, run)
        lo = 0 if a.around is None else max(0, a.around - a.span)
        hi = len(entries) if a.around is None else min(len(entries), a.around + a.span)
        replay.apply(run, a.log, entries, 0, lo)
        with open(a.log, "rb") as lf:
            for i in range(lo, hi):
                e = entries[i]
                if e.flags & 1 or not e.nsec:
                    if a.ino is None:
                        print("%5d  ---------------- flush ----------------" % i)
                    continue
                fs = Fs(run)
                spb = fs.bs // 512
                b0, nb = e.sector // spb, max(1, e.nsec // spb)
                lf.seek(e.data_at)
                data = lf.read(e.nsec * 512)
                what = []
                for k in range(nb):
                    b = b0 + k
                    new = data[k * fs.bs:(k + 1) * fs.bs]
                    st = fs.static(b)
                    if st and st.startswith("inode table"):
                        st = "inode table: " + describe_itable(fs.block(b), new, fs, b)
                    if not st:
                        st = own_final.get(b)
                        if st and st.startswith("INDIRECT"):
                            st += " (%d pointers)" % sum(1 for p in struct.unpack("<%dI" % (fs.bs // 4), new) if p)
                    if not st:
                        st = "unowned at the end (freed later, or never linked)"
                    what.append(st)
                fs.f.close()
                replay.apply(run, a.log, entries, i, i + 1)
                if a.ino is not None and not any(("ino %d " % a.ino) in w + " " for w in what):
                    continue
                if nb > 1 and all(w.startswith("data ino") for w in what):
                    text = "%s .. %s" % (what[0], what[-1].split("lblk ")[1])
                else:
                    text = " | ".join(what)
                print("%5d  blocks %d+%d  %s%s" % (i, b0, nb, text, "   <== cut after this" if a.around is not None and i == a.around - 1 else ""))


if __name__ == "__main__":
    main()
