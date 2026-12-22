#!/usr/bin/env python3
"""A file that is replaced by a rename must survive a power cut: whatever the cut, its name shows one complete version,
the one that the last finished sync covered or a later one. No version is fsynced (--fsync: each is, before its rename).

agentd replaces files this way (fs.write), and so do most tools that call their writes atomic. ext2 has no journal, so
this rests on the order of the driver's writes alone: the data of all files before any metadata, the new inode before the
directory entry that names it, and the old inode's end after that.

The same for a file that comes from another directory (cross), a target with a second hard link that is replaced or removed
later (link), and a directory over an empty one (dir, and crossdir from another directory): the name must stay, with the
empty directory or the new one with all of its file. A directory that moves to another directory has two names while only
one of the two blocks is on the disk, and e2fsck clears one of them: then either name will do.
--nomem N: about one allocation in N fails during the renames and during syncs. A rename may then say so (ENOMEM) but
not give up the order.

usage: replace.py --image IMG [--harness DIR] [--seeds N] [--ops N] [--cuts N] [--every N] [--fsync] [--kinds K,K] [--nomem N]
Every seed writes a log on the host harness (tools/ext2host); the disk is rebuilt at --cuts places (half of them with a
random part of the writes that no flush had covered), repaired by e2fsck and read back.
"""
import argparse
import os
import subprocess
import sys
import tempfile

import replay


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--image", required=True)
    ap.add_argument("--harness", default=None)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--seeds", type=int, default=3)
    ap.add_argument("--ops", type=int, default=24)
    ap.add_argument("--cuts", type=int, default=40)
    ap.add_argument("--every", type=int, default=3)
    ap.add_argument("--fsync", action="store_true")
    ap.add_argument("--kinds", default="plain", help="of plain, cross, link, dir, crossdir")
    ap.add_argument("--nomem", type=int, default=0)
    a = ap.parse_args()
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")
    problems, ncuts = [], 0
    with tempfile.TemporaryDirectory(prefix="ext2replace-") as tmp:
        harness = a.harness or os.path.join(tmp, "harness")
        if not a.harness:
            here = os.path.dirname(os.path.abspath(__file__))
            subprocess.run(["sh", os.path.join(here, "..", "ext2host", "build.sh"), harness], check=True)
        exe, marked = os.path.join(harness, "ext2crash"), os.path.join(tmp, "marked.img")
        replay.copy(a.image, marked)
        replay.poison_free(marked, 2048)
        for kind, seed in [(k, n) for k in a.kinds.split(",") for n in range(a.seed, a.seed + a.seeds)]:
            work, log, run, img = (os.path.join(tmp, n) for n in ("work.img", "log", "run.img", "cut.img"))
            replay.copy(marked, work)
            r = subprocess.run([exe, "replace", work, log, str(seed), str(a.ops), str(int(a.fsync)), str(a.every), kind, str(a.nomem)],
                               capture_output=True, text=True, env=env)
            if r.returncode:
                raise RuntimeError("workload failed (%s seed %d): %s" % (kind, seed, r.stderr[-1000:]))
            versions, names, synced = {}, [], []    # path -> its versions; (log length, versions of each path, names by then)
            for line in r.stdout.splitlines():
                w = line.split()
                if w[0] == "V":
                    versions.setdefault(w[1], []).append("%s:%s" % (w[2], w[3]))
                elif w[0] == "A":
                    versions.setdefault(w[1], []).append("-")
                elif w[0] == "L":
                    versions.setdefault(w[1], []).append(versions[w[2]][-1])
                elif w[0] == "R":
                    names.append(line)
                elif w[0] == "S":
                    synced.append((int(w[1]), {p: len(v) for p, v in versions.items()}, len(names)))
            entries, _ = replay.parse_log(log)
            replay.copy(marked, run)
            done = 0
            cuts = replay.pick_cuts(entries, seed, a.cuts // 2, "prefix") + replay.pick_cuts(entries, seed + 1, a.cuts // 2, "reorder")
            for cut in sorted(cuts, key=lambda c: c.upto):
                have = [(n, m) for at, n, m in synced if at <= cut.upto]
                replay.apply(run, log, entries, done, cut.upto)
                done = cut.upto
                if not have:
                    continue                        # the files did not exist for certain yet
                replay.copy(run, img)
                replay.apply(img, log, entries, 0, 0, cut.subset)
                label = "%s seed %d cut %d+%d" % (kind, seed, cut.upto, len(cut.subset))
                ncuts += 1
                rc, text = replay.e2fsck(img, "y")
                if rc > 1:
                    problems.append("%s: e2fsck -fy: exit %d: %s" % (label, rc, text[-300:]))
                    continue
                manifest = os.path.join(tmp, "manifest")
                with open(manifest, "w") as f:
                    for p, v in sorted(versions.items()):
                        n = have[-1][0].get(p, 0)
                        f.write("F %s %s\n" % (p, " ".join(v[n - 1:] if n else ["-"] + v)))
                    f.writelines(line + "\n" for line in names[:have[-1][1]])
                r = subprocess.run([exe, "verify", img, manifest, "/crash"], capture_output=True, text=True, env=env)
                if r.returncode:
                    problems.append("%s: %s" % (label, " | ".join(r.stderr.strip().splitlines()[-4:])[-300:]))
    for p in problems[:20]:
        print("FAIL " + p)
    print("replace: %d cuts, %d problems" % (ncuts, len(problems)))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
