"""CPython in a guest: a pinned python-build-standalone (static musl) with a trimmed stdlib, on a larger disk image.

The tarball and the pytest wheels are fetched once into ~/.cache/coal-testkit/python and verified against the SHA-256
pins below. The guest image is the build's disk plus /py, made as FAT16 of COAL_TESTKIT_PYTHON_IMAGE_MB (default 160,
at most 250 with 4 KiB clusters) and cached per kernel build.
"""
import contextlib
import fcntl
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

from .model import Test
from .qemu import GuestSpec

HERE = os.path.dirname(os.path.abspath(__file__))
GUEST = os.path.join(os.path.dirname(HERE), "guest")
CACHE = os.path.join(os.environ.get("XDG_CACHE_HOME") or os.path.expanduser("~/.cache"), "coal-testkit", "python")
IMAGE_MB = int(os.environ.get("COAL_TESTKIT_PYTHON_IMAGE_MB", "160"))

PBS_URL = ("https://github.com/astral-sh/python-build-standalone/releases/download/20241206/"
           "cpython-3.12.8%2B20241206-x86_64-unknown-linux-musl-install_only.tar.gz")
PBS_SHA256 = "6f305888703691dd04cfff85284d23ea0b0146ed7c4415e472f1fb72b3f32cdf"
WHEELS = {      # pure-python, installed by unpacking: the guest has no pip
    "pytest-8.3.4-py3-none-any.whl": "50e16d954148559c9a74109af1eaf0c945ba2d8f30f0a3d3335edde19788b6f6",
    "pluggy-1.5.0-py3-none-any.whl": "44e1ad92c8ca002de6377e165f3e0f1be63266ab4d554740532335b9d75ea669",
    "iniconfig-2.0.0-py3-none-any.whl": "b6a85871a79d2e3b22d2d1b94ac2824226a63c6b741c88f7ae975f18b6778374",
    "packaging-24.2-py3-none-any.whl": "09abb1bccd265c01f4a3aa3f7a7db064b36514d2cba19a2f694fe6150451a759",
}
RECIPE = 3      # bump when the trimming or layout below changes
DROP = ("test", "tests", "idlelib", "tkinter", "turtledemo", "lib2to3", "ensurepip", "pydoc_data", "site-packages",
        "config-3.12-x86_64-linux-gnu", "__pycache__", "venv", "distutils")
DROP_FILES = ("turtle.py", "pydoc.py", "this.py", "antigravity.py")


def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _fetch(url, sha, dest):
    """Download url to dest unless dest already has the pinned hash; a wrong download is deleted and fails."""
    if os.path.exists(dest) and _sha256(dest) == sha:
        return dest
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    tmp = dest + ".part"
    with urllib.request.urlopen(url, timeout=120) as r, open(tmp, "wb") as f:
        shutil.copyfileobj(r, f)
    got = _sha256(tmp)
    if got != sha:
        os.unlink(tmp)
        raise RuntimeError("%s: sha256 %s, pinned %s" % (url, got, sha))
    os.replace(tmp, dest)
    return dest


def _wheels():
    """The pytest wheels, from the cache or through `pip download --require-hashes` on the host."""
    paths = [os.path.join(CACHE, w) for w in WHEELS]
    if all(os.path.exists(p) and _sha256(p) == s for p, s in zip(paths, WHEELS.values())):
        return paths
    with tempfile.TemporaryDirectory() as t:
        req = os.path.join(t, "req.txt")
        with open(req, "w") as f:
            for w, s in WHEELS.items():
                f.write("%s==%s --hash=sha256:%s\n" % (w.split("-")[0], w.split("-")[1], s))
        subprocess.run([sys.executable, "-m", "pip", "download", "--no-deps", "--only-binary=:all:", "--require-hashes",
                        "-r", req, "-d", CACHE], check=True, stdout=subprocess.DEVNULL)
    return paths


def _tree():
    """Directory with the trimmed Python tree (bin/python3.12, lib/python3.12/*.pyc, site-packages), built once."""
    tree = os.path.join(CACHE, "tree-r%d" % RECIPE)
    if os.path.exists(os.path.join(tree, "done")):
        return tree
    tgz = _fetch(PBS_URL, PBS_SHA256, os.path.join(CACHE, os.path.basename(PBS_URL).replace("%2B", "+")))
    wheels = _wheels()
    shutil.rmtree(tree, ignore_errors=True)
    raw = tree + ".raw"
    shutil.rmtree(raw, ignore_errors=True)
    os.makedirs(raw)
    with tarfile.open(tgz) as t:
        t.extractall(raw, filter="data")
    src = os.path.join(raw, "python")
    lib = os.path.join(src, "lib", "python3.12")
    sp = os.path.join(lib, "site-packages")
    os.makedirs(sp, exist_ok=True)
    import zipfile
    for w in wheels:
        with zipfile.ZipFile(w) as z:
            z.extractall(sp)
    py = os.path.join(src, "bin", "python3.12")
    for root, dirs, files in os.walk(lib):                  # drop what a guest does not need
        for d in [d for d in dirs if d in DROP and not (d == "site-packages" and root == lib)]:
            shutil.rmtree(os.path.join(root, d))
            dirs.remove(d)
        for f in files:
            if root == lib and f in DROP_FILES:
                os.unlink(os.path.join(root, f))
    subprocess.run([py, "-I", "-m", "compileall", "-q", "-b", "--invalidation-mode", "unchecked-hash", "-j", "0", "-d", "/py/lib/python3.12", lib],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for root, dirs, files in os.walk(lib):                  # sourceless: keep only the .pyc files (and the license)
        for f in files:
            if not f.endswith(".pyc") and f != "LICENSE.txt":
                os.unlink(os.path.join(root, f))
    os.makedirs(os.path.join(tree, "bin"))
    subprocess.run(["strip", "-o", os.path.join(tree, "bin", "python3.12"), py], check=True)
    shutil.copytree(lib, os.path.join(tree, "lib", "python3.12"))
    shutil.rmtree(raw)
    open(os.path.join(tree, "done"), "w").close()
    for old in os.listdir(CACHE):
        if old.startswith("tree-r") and os.path.join(CACHE, old) != tree:
            shutil.rmtree(os.path.join(CACHE, old), ignore_errors=True)
    return tree


def _mtools(*args, **kw):
    return subprocess.run(list(args), check=True, stdout=subprocess.DEVNULL, **kw)


def _image(base_disk):
    """The base disk's files plus /py on a bigger FAT16 image, cached per base disk, size and recipe."""
    key = hashlib.sha256(("%s %d %d" % (_sha256(base_disk), IMAGE_MB, RECIPE)).encode()).hexdigest()[:16]
    img = os.path.join(CACHE, "image-%dm.img" % IMAGE_MB)
    os.makedirs(CACHE, exist_ok=True)
    with open(img + ".lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if os.path.exists(img + ".key") and open(img + ".key").read() == key and os.path.exists(img):
            return img
        tree = _tree()
        with tempfile.TemporaryDirectory(dir=CACHE) as t:
            _mtools("mcopy", "-s", "-n", "-i", base_disk, "::/", t)
            with contextlib.suppress(FileNotFoundError):
                os.unlink(img)
            _mtools("mkfs.fat", "-C", "-F", "16", "-s", "8", "-R", "4", "-r", "512", img, str(IMAGE_MB * 1024))
            top = sorted(os.listdir(t))
            _mtools("mcopy", "-s", "-n", "-i", img, *[os.path.join(t, n) for n in top], "::/")
        _mtools("mmd", "-i", img, "::/py")
        _mtools("mcopy", "-s", "-n", "-i", img, tree + "/bin", tree + "/lib", "::/py/")
        with open(img + ".key", "w") as f:
            f.write(key)
    return img


def _script(name):
    with open(os.path.join(GUEST, name), "rb") as f:
        return f.read()


def tests():
    from .difftest_suites import Files
    out = []
    for name, script, expect, cost in (("core", "py_core.py", r"py_core: \d+ checks, 0 failed", 120),
                                       ("pytest", "py_pytest.py", r"py_pytest: \d+ passed, 0 failed", 60)):
        files = Files(lambda s=script: {"/py/" + s: _script(s)})
        out.append(Test("python", name, guest=GuestSpec(argv=["/py/bin/python3.12", "/py/" + script], memory_mb=256,
                                                         budget_s=600, files=files, image=_image),
                        deterministic=True, cost_s=cost, tags=("guest", "python"), needs=("qemu", "mtools", "mkfs.fat", "strip"),
                        expect=expect, count=re.compile(r"(\d+) (?:checks|passed), \d+ failed")))
    return out
