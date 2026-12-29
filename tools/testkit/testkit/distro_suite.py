"""Real distribution binaries in a guest, compared with the same commands on the host.

The host (Ubuntu) supplies bash, coreutils, tar, gzip, sed, awk, grep, find, git, gcc and friends. The tree builder copies each
chosen program with its ldd closure (symbolic links are followed, FAT has none) into a staging tree under
~/.cache/coal-testkit/distro, writes manifest.json with the SHA-256 of every file (so a change of host packages is visible and
the image key changes), and builds a FAT16 image from the base disk plus that tree. Each workload is a shell script under
tools/testkit/guest/distro; the guest runs it with the guest's bash, the test runs it again on the host and the two outputs must be
identical. Scripts print nothing that varies (no dates, pids or absolute paths of the working directory).
"""
import difflib
import fcntl
import glob
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import tempfile

from .model import Test
from .qemu import GuestSpec

HERE = os.path.dirname(os.path.abspath(__file__))
GUEST = os.path.join(os.path.dirname(HERE), "guest", "distro")
CACHE = os.path.join(os.environ.get("XDG_CACHE_HOME") or os.path.expanduser("~/.cache"), "coal-testkit", "distro")
IMAGE_MB = int(os.environ.get("COAL_TESTKIT_DISTRO_IMAGE_MB", "200"))
RECIPE = 1

BASH = ["bash", "sh", "dash"]
COREUTILS = ["ls", "cat", "cp", "mv", "rm", "mkdir", "rmdir", "ln", "touch", "chmod", "echo", "printf", "true", "false", "test", "[",
             "head", "tail", "wc", "sort", "uniq", "cut", "tr", "tee", "env", "basename", "dirname", "readlink", "realpath", "seq",
             "sleep", "expr", "date", "id", "uname", "stat", "du", "df", "od", "md5sum", "sha256sum", "cksum", "split", "paste", "join",
             "comm", "fold", "nl", "rev", "tac", "yes", "xargs", "find", "grep", "egrep", "fgrep", "sed", "awk", "tar", "gzip", "gunzip",
             "zcat", "diff", "cmp", "which", "pwd", "kill", "ps", "mktemp", "install", "dd", "sync", "wc", "nproc", "whoami", "hostname", "mkfifo", "bc", "ls", "tr"]
GIT = ["git"]
PYTHON = ["python3.12"]
GCC = ["gcc", "make", "size", "as", "ld", "touch"]
NODE = ["node"]
RUST_ROOT = os.path.realpath(os.path.expanduser("~/.rustup/toolchains/stable-x86_64-unknown-linux-gnu"))
PROGRAMS = {"pystd": [], "bash": BASH, "coreutils": COREUTILS, "git": GIT, "gcc": GCC, "python": PYTHON, "node": NODE, "rust": ["cc", "ld.bfd"], "dns": ["getent"],
            "privs": ["chown", "su", "runuser", "setpriv", "capsh", "ipcs"], "postgres": []}
EXTRA = {"git": {"/usr/lib/git-core/git": "/usr/bin/git", "/usr/lib/git-core/git-upload-pack": "/usr/bin/git",
                 "/usr/lib/git-core/git-receive-pack": "/usr/bin/git"},
         "privs": {"/bin/bash": "/usr/bin/bash"}}          # guest path -> host path: git runs itself by this name for upload-pack, receive-pack, ...


def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _closure(binary):
    """The shared objects a program needs and its interpreter, as absolute paths (ldd of the host)."""
    out = subprocess.run(["ldd", binary], capture_output=True, text=True).stdout
    libs = set()
    for line in out.splitlines():
        m = re.search(r"(/\S+)", line.split("=>")[-1] if "=>" in line else line)
        if m and os.path.exists(m.group(1)):
            libs.add(m.group(1))
    return libs


def _tree(names, extra=None, listed=()):
    """Stage the programs and their libraries; returns the directory and the manifest."""
    wanted = {}
    for n in names:
        p = shutil.which(n, path="/usr/bin:/bin:/usr/sbin:/sbin:/opt/node22/bin")
        if p:
            wanted[n] = os.path.realpath(p)
    files = {}                                  # guest path -> host path (symlinks resolved)
    for n, real in wanted.items():
        files["/usr/bin/" + n] = real
        for lib in _closure(real):
            files[lib if lib.startswith("/lib64/") else "/lib/x86_64-linux-gnu/" + os.path.basename(lib)] = os.path.realpath(lib)
    for g, h in (extra or {}).items():
        files[g] = os.path.realpath(h)
    for g in listed:                            # files named by path (headers, crt files, cc1): the host's own, and what they link against
        files[g] = os.path.realpath(g)
        if g.endswith((".py", ".pyc", ".h", ".txt", ".json")):
            continue                            # no shared libraries to find (the stdlib group lists thousands of these)
        for lib in _closure(files[g]):
            if os.path.realpath(lib).startswith(RUST_ROOT):
                continue                        # the toolchain's own libraries are listed at their host path
            files[lib if lib.startswith("/lib64/") else "/lib/x86_64-linux-gnu/" + os.path.basename(lib)] = os.path.realpath(lib)
    manifest = {g: _sha256(h) for g, h in sorted(files.items())}
    key = hashlib.sha256(json.dumps([RECIPE, manifest], sort_keys=True).encode()).hexdigest()[:16]
    tree = os.path.join(CACHE, "tree-" + key)
    if not os.path.exists(os.path.join(tree, "done")):
        shutil.rmtree(tree, ignore_errors=True)
        for g, h in files.items():
            dest = tree + g
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            if g.startswith("/usr/bin/") and os.path.getsize(h) > 100000:     # (strip breaks libLLVM: it leaves a segment whose offset and address disagree modulo its alignment)
                subprocess.run(["strip", "-o", dest, h], stderr=subprocess.DEVNULL)
            if not os.path.exists(dest):
                shutil.copyfile(h, dest)
            os.chmod(dest, 0o755)
        with open(os.path.join(tree, "manifest.json"), "w") as f:
            json.dump(manifest, f, indent=1, sort_keys=True)
        open(os.path.join(tree, "done"), "w").close()
    return tree, key


def _rust_files():
    """The toolchain at its host path (the guest gets the same paths): cargo, rustc, the compiler and LLVM libraries, the std libraries of the host target."""
    out = [os.path.join(RUST_ROOT, "bin", "cargo"), os.path.join(RUST_ROOT, "bin", "rustc")]
    out += sorted(glob.glob(os.path.join(RUST_ROOT, "lib", "*.so*")))
    for d, _, names in os.walk(os.path.join(RUST_ROOT, "lib", "rustlib", "x86_64-unknown-linux-gnu")):
        out += [os.path.join(d, n) for n in sorted(names)]
    return [p for p in out if os.path.isfile(p)]


PYSTD_SKIP = ("test", "tests", "idlelib", "tkinter", "turtledemo", "lib2to3", "ensurepip", "site-packages", "dist-packages")


def _pystd():
    """The whole Python standard library of the host (what pytest and friends import), without tests and GUI parts."""
    root = "/usr/lib/python3.12"
    out = []
    for d, dirs, names in os.walk(root):
        dirs[:] = sorted(x for x in dirs if x not in PYSTD_SKIP)
        out += [os.path.join(d, n) for n in sorted(names) if n.endswith((".py", ".pyc", ".so", ".json", ".txt"))]
    return out


def _listed(group):
    if group == "pystd":
        return _pystd()
    path = os.path.join(GUEST, group + ".files")
    out = _rust_files() if group == "rust" and os.path.isdir(RUST_ROOT) else []
    if not os.path.exists(path):
        return out
    with open(path) as f:
        return out + [l.strip() for l in f if l.strip() and not l.startswith("#")]


def _stamp_pycs(root, epoch):
    """The image gives every file the build epoch as its mtime, and Python only trusts a timestamp-based .pyc whose recorded
    source mtime equals the source's; without this every import would be compiled again in the guest."""
    for d, _, names in os.walk(root):
        for n in names:
            if not n.endswith(".pyc"):
                continue
            path = os.path.join(d, n)
            with open(path, "r+b") as f:
                head = f.read(16)
                if len(head) == 16 and head[4:8] == b"\0\0\0\0":      # flags 0: validated by source mtime and size
                    f.seek(8)
                    f.write(struct.pack("<I", epoch & 0xFFFFFFFF))


WANTS = {"dns": ("git", "getent"), "privs": ("runuser", "setpriv", "capsh"), "postgres": ("runuser", "/usr/lib/postgresql/16/bin/postgres")}
NODE_GROUPS = ("bash", "coreutils", "node")
DNS_GROUPS = ("bash", "coreutils", "git", "python", "pystd", "dns")
PRIVS_GROUPS = ("bash", "coreutils", "python", "privs")
POSTGRES_GROUPS = ("bash", "coreutils", "privs", "postgres")
RUST_GROUPS = ("bash", "coreutils", "gcc", "rust")


def image(base_disk, groups=("bash", "coreutils", "git", "gcc", "python"), mb=IMAGE_MB):
    """The base disk's files plus the staged tree on a bigger ext2 image, cached per base disk, tree and size."""
    from . import ext2img
    names = sorted({n for g in groups for n in PROGRAMS[g]})
    tree, tkey = _tree(names, {g: h for grp in groups for g, h in EXTRA.get(grp, {}).items()}, [p for grp in groups for p in _listed(grp)])
    key = hashlib.sha256(("pyc1 %s %s %d" % (_sha256(base_disk), tkey, mb)).encode()).hexdigest()[:16]
    img = os.path.join(CACHE, "image-ext2-%dm%s.img" % (mb, "" if mb == IMAGE_MB else "-" + "-".join(groups)))
    os.makedirs(CACHE, exist_ok=True)
    with open(img + ".lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if os.path.exists(img + ".key") and open(img + ".key").read() == key and os.path.exists(img):
            return img
        with tempfile.TemporaryDirectory(dir=CACHE) as t:
            extra = os.path.join(t, "extra")
            shutil.copytree(tree, extra, symlinks=True, ignore=shutil.ignore_patterns("done", "manifest.json"))
            _stamp_pycs(extra, ext2img.mkext2().EPOCH)
            ext2img.rebuild(base_disk, img, extra, size_mib=mb)
        with open(img + ".key", "w") as f:
            f.write(key)
    return img


def _script(name):
    with open(os.path.join(GUEST, name), "rb") as f:
        return f.read()


def _block(text):
    """What lies between the @@BEGIN and @@END lines, or None."""
    return text[text.find("@@BEGIN\n") + 8:text.rfind("@@END")] if "@@BEGIN\n" in text and "@@END" in text else None


def _host_output(script):
    """The script run by the host's bash in a fresh directory, with the same environment the guest gives it."""
    with tempfile.TemporaryDirectory() as w:
        src = os.path.join(w, "script.sh")
        with open(src, "wb") as f:
            f.write(_script(script))
        os.mkdir(os.path.join(w, "w"))
        p = subprocess.run(["/bin/bash", src, os.path.join(w, "w")], cwd=w, env={"PATH": "/usr/bin:/bin", "LC_ALL": "C", "TZ": "UTC", "HOME": w},
                           capture_output=True, text=True, timeout=300)
        return _block(p.stdout)


def _same_as_host(script):
    def check(text):
        got = _block(text)
        if got is None:
            return "the guest script printed no @@BEGIN/@@END block"
        want = _host_output(script)
        if got.strip() == want.strip():
            return None
        a, b = got.strip().splitlines(), want.strip().splitlines()
        for i, (x, y) in enumerate(zip(a, b)):
            if x != y:
                return "output differs from the host at line %d: guest %r, host %r; the guest went on:\n    %s" % (
                    i + 1, x, y, "\n    ".join(a[i + 1:i + 25]))
        return "output length differs from the host: guest %d lines, host %d lines" % (len(a), len(b))
    return check


def _same_as_expected(name):
    """For a workload the host cannot run as it is (w_dns.sh needs its own resolv.conf and port 53): the output Linux gave, kept beside the script."""
    def check(text):
        got, want = _block(text), _block(_script(name).decode())
        return None if got is not None and got.split("\n") == want.split("\n") else "output differs from %s:\n    %s" % (name, "\n    ".join(l for l in difflib.unified_diff(want.splitlines(), (got or text).splitlines(), "linux", "coal", lineterm="")))
    return check


def tests():
    from .difftest_suites import Files
    out = []
    for name, script, cost in (("bash", "w_bash.sh", 60), ("coreutils", "w_coreutils.sh", 120), ("git", "w_git.sh", 180), ("gcc", "w_gcc.sh", 300), ("python", "w_python.sh", 300), ("meas", "w_meas.sh", 120), ("scale", "w_scale.sh", 300), ("node", "w_node.sh", 300), ("cargo", "w_cargo.sh", 900), ("loop", "w_loop.sh", 70)):
        files = Files(lambda s=script: {"/d/" + s: _script(s)})
        out.append(Test("distro", name, guest=GuestSpec(argv=["/usr/bin/bash", "/d/" + script, "/tmp/w"], memory_mb={"node": 512, "cargo": 1024}.get(name, 256), budget_s=int(os.environ.get("COAL_DISTRO_BUDGET_S", "600")),
                                                        files=files, image=(lambda base: image(base, NODE_GROUPS, 320)) if name == "node" else (lambda base: image(base, RUST_GROUPS, 1200)) if name == "cargo" else image),
                        deterministic=True, cost_s=cost, tags=("guest", "distro") + (("long",) if name in ("meas", "scale") else ()), needs=("qemu", "e2fsprogs", "strip", "bash"),
                        expect=r"@@END", check=(lambda text: "RESULT " + " | ".join(l for l in text.splitlines() if "MEAS" in l)) if name in ("meas", "scale") else _same_as_host(script), count=re.compile(r"@@END (\d+)")))
    for name, groups, mb, memory, cost in (("dns", DNS_GROUPS, 160, 256, 60), ("privs", PRIVS_GROUPS, 120, 256, 60), ("postgres", POSTGRES_GROUPS, 260, 512, 300)):
        files = Files(lambda n=name: {"/d/w_%s.sh" % n: _script("w_%s.sh" % n)})
        out.append(Test("distro", name, guest=GuestSpec(argv=["/usr/bin/bash", "/d/w_%s.sh" % name, "/tmp/w"], memory_mb=memory, budget_s=600,
                                                        files=files, image=lambda base, g=groups, m=mb: image(base, g, m)),
                        deterministic=True, cost_s=cost, tags=("guest", "distro"), needs=("qemu", "e2fsprogs", "strip", "bash") + WANTS.get(name, ()),
                        expect=r"@@END", check=_same_as_expected("w_%s.expected" % name), count=re.compile(r"@@END (\d+)")))
    out.append(Test("distro", "context", cmd=["{py}", "tools/harness/distro_context_test.py", "--build-dir", "{build}"], cost_s=600,
                    tags=("distro", "host-io"), count=re.compile(r"^(ok) ", re.M), qemu=True, deterministic=True,
                    needs=("qemu", "cmake", "e2fsprogs", "strip", "git", "gcc"), env={}))
    return out
