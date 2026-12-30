#!/usr/bin/env python3
"""Packs a build of Coal so that it runs without a compiler: tools, kernel, images and licences in one archive.

    make_release.py --build-dir BUILD [--out DIR]

Writes coal-VERSION-linux-x86_64.tar.gz and SHA256SUMS. The host that unpacks it needs Linux on x86_64, Python 3.9+, QEMU and e2fsprogs
(qemu-utils too, for forks). The archive has no kernel.iso, because that holds GRUB (GPL), and no Ubuntu root. The same build packed
twice gives the same archive. Publishing it is a decision of its own: nothing here uploads anything."""
import argparse
import gzip
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path[:0] = [os.path.join(ROOT, "tools", "coal-gateway"), os.path.join(ROOT, "tools", "testkit")]
from coal_gateway import recorder, verdict, vmfork  # noqa: E402

EPOCH = 1767225600                                               # 2026-01-01, as in the images
TREES = ("tools/coal-gateway/coal_gateway", "tools/coal-gateway/examples", "tools/testkit/testkit", "docs")
FILES = ("LICENSE", "SECURITY.md", "tools/coal", "tools/coal-mcp/server.py", "tools/coal-mcp/README.md", "src/CoalOS/VERSION",
         "src/CoalOS/scripts/mkext2.py")
PUT = {"tools/release/README.release.md": "README.md", "tools/release/coal": "coal", "tools/release/coal-mcp": "coal-mcp",
       "tools/release/THIRD_PARTY.md": "THIRD_PARTY.md"}


def git(*args):
    return subprocess.run(["git", "-C", ROOT] + list(args), capture_output=True, text=True, check=True).stdout


def sha(path):
    return recorder.sha256_file(path)


def add(tar, path, name):
    """One file or directory with fixed owner, time and mode. A hole in an image becomes zeros, which gzip makes small."""
    i = tar.gettarinfo(path, name)
    i.uid = i.gid = 0
    i.uname = i.gname = ""
    i.mtime = EPOCH
    i.mode = 0o755 if i.isdir() or os.access(path, os.X_OK) and not name.endswith((".img", ".elf")) else 0o644
    if i.isfile():
        i.type = tarfile.REGTYPE                                 # never a hard link to an earlier entry
        i.size = os.path.getsize(path)
        with open(path, "rb") as f:
            tar.addfile(i, f)
    else:
        tar.addfile(i)


def lay_out(build, top):
    """The unpacked release in directory `top`."""
    tracked = git("ls-files", "-z", *TREES, *FILES, *PUT, "tools/release/licenses").split("\0")
    for name in filter(None, tracked):
        to = PUT.get(name, name.replace("tools/release/licenses", "licenses"))
        os.makedirs(os.path.dirname(os.path.join(top, to)), exist_ok=True)
        shutil.copy2(os.path.join(ROOT, name), os.path.join(top, to))
    out = os.path.join(top, "build")
    os.makedirs(out)
    d = {"version": open(os.path.join(ROOT, "src/CoalOS/VERSION")).read().strip(), "commit": git("rev-parse", "HEAD").strip(), "verdict": {}}
    for name in verdict.IMAGES:
        g = verdict.coal_guest(build, name)
        subprocess.run(["cp", "--sparse=always", g.image, os.path.join(out, "verdict-%s.img" % name)], check=True)
        d["verdict"][name] = {"file": "verdict-%s.img" % name, "sha256": sha(g.image)}
    shutil.copyfile(g.kernel, os.path.join(out, "verdict-kernel.elf"))
    d["verdict"]["kernel"] = {"file": "verdict-kernel.elf", "sha256": sha(g.kernel)}
    d["verdict"]["built_with"] = g.built_with
    shutil.copyfile(g.kernel, os.path.join(out, "kernel.bin"))   # the bare form: no paths of the build host
    for f in ("disk.pristine.img", "built-with.txt"):
        subprocess.run(["cp", "--sparse=always", os.path.join(build, f), os.path.join(out, f)], check=True)
    with open(os.path.join(out, "release.json"), "w") as f:
        json.dump(d, f, indent=1, sort_keys=True)
    shim = os.path.join(top, "tools", "coal-gateway", "shim")
    os.makedirs(shim)
    src = os.path.join(shim, os.path.basename(vmfork.shim_path()).replace(".so", ".c"))
    with open(src, "w") as f:
        f.write(vmfork.SHIM_SOURCE)
    subprocess.run(["gcc", "-shared", "-fPIC", "-O2", "-s", "-Wl,--build-id=none", "-o", src[:-2] + ".so", os.path.basename(src), "-ldl", "-lpthread"], check=True, cwd=shim)
    return d


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--build-dir", required=True)
    ap.add_argument("--out", default=os.path.join(ROOT, "dist"))
    ap.add_argument("--allow-dirty", action="store_true", help="pack a checkout with changes that are not committed (for tests)")
    a = ap.parse_args()
    if git("status", "--porcelain").strip() and not a.allow_dirty:
        sys.exit("make_release: the checkout has changes that are not committed")
    os.makedirs(a.out, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="coal-release-") as tmp:
        top = os.path.join(tmp, "coal")
        d = lay_out(os.path.abspath(a.build_dir), top)
        name = "coal-%s-linux-x86_64" % d["version"]
        path = os.path.join(a.out, name + ".tar.gz")
        with open(path + ".part", "wb") as raw, gzip.GzipFile("", "wb", 9, raw, EPOCH) as z, tarfile.open(fileobj=z, mode="w", format=tarfile.PAX_FORMAT) as tar:
            add(tar, top, name)
            for base, dirs, files in os.walk(top):
                dirs.sort()
                for n in sorted(dirs + files):
                    p = os.path.join(base, n)
                    add(tar, p, os.path.join(name, os.path.relpath(p, top)))
        os.replace(path + ".part", path)
    digest = hashlib.sha256(open(path, "rb").read()).hexdigest()
    with open(os.path.join(a.out, "SHA256SUMS"), "w") as f:
        f.write("%s  %s\n" % (digest, os.path.basename(path)))
    print("%s  %.1f MB  sha256 %s  commit %s" % (path, os.path.getsize(path) / 1e6, digest, d["commit"][:12]))


if __name__ == "__main__":
    main()
