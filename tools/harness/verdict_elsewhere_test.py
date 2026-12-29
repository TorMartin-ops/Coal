#!/usr/bin/env python3
"""A receipt made with one build is checked with another build of the same sources in another directory (docs/agent-vm/verdict.md).

    verdict_elsewhere_test.py --build-dir BUILD

Copies the sources to a directory with a longer name and builds them there with another umask, TMPDIR and cache, so that nothing of the
first build is reused but the downloaded Python archives. Both builds are made by the tools of this host: other versions are not tested."""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path[:0] = [HERE, os.path.join(ROOT, "tools", "coal-gateway"), os.path.join(ROOT, "tools", "testkit")]
from coal_gateway import recorder, verdict  # noqa: E402
from testkit import python_suite  # noqa: E402
from verdict_test import check, failures, write  # noqa: E402

SHOWS = "python3 -m pytest -q; code=$?; uname -a; ls -la / /bin /usr/bin /py/lib/python3.12 | cksum; dmesg | cksum; exit $code"


def sources(to):
    """The files of this checkout as they are now, committed or not."""
    names = subprocess.run(["git", "-C", ROOT, "ls-files", "-z", "-co", "--exclude-standard"], capture_output=True).stdout.split(b"\0")
    for name in filter(None, map(os.fsdecode, names)):
        if os.path.lexists(os.path.join(ROOT, name)):
            os.makedirs(os.path.dirname(os.path.join(to, name)), exist_ok=True)
            shutil.copy2(os.path.join(ROOT, name), os.path.join(to, name), follow_symlinks=False)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    here = os.path.abspath(ap.parse_args().build_dir)
    tmp = tempfile.mkdtemp(prefix="verdict-elsewhere-")
    try:
        there, cache = os.path.join(tmp, "a directory", "with-a-longer-name", "coal"), os.path.join(tmp, "cache")
        sources(there)
        build = os.path.join(there, "out")
        env = dict(os.environ, XDG_CACHE_HOME=cache, TMPDIR="/dev/shm" if os.access("/dev/shm", os.W_OK) else tmp)
        env.pop("COAL_BUILD_DIR", None)

        def run(*cmd):
            r = subprocess.run(cmd, capture_output=True, text=True, env=env, cwd=tmp, umask=0o077)
            return r.returncode, r.stdout + r.stderr
        for cmd in (["cmake", "-S", os.path.join(there, "src", "CoalOS"), "-B", build], ["cmake", "--build", build, "-j", "1"]):
            code, out = run(*cmd)
            check("the sources build in another directory: " + ("configure" if "-S" in cmd else "build"), code == 0, out[-1500:])
            if code:
                return 1
        mine = verdict.coal_guest(here)
        archives, new = python_suite.CACHE, os.path.join(cache, "coal-testkit", "python")
        os.makedirs(new)
        for name in os.listdir(archives):
            if name.endswith((".whl", ".tar.gz")):
                shutil.copy(os.path.join(archives, name), new)
        with open(os.path.join(build, "kernel.bin"), "rb") as f:
            bare = verdict.bare_elf(f.read())
        with open(mine.kernel, "rb") as f:
            check("the kernel a verdict starts is the same file", f.read() == bare)
        check("the disk is the same file", *(lambda a, b: (a == b, (a, b)))(*(recorder.sha256_file(os.path.join(d, "disk.pristine.img")) for d in (here, build))))

        tree = write(os.path.join(tmp, "tree"), {"n.py": "N = 1\n", "test_n.py": "import n\n\n\ndef test_n():\n    assert n.N == 1\n"})
        receipt = os.path.join(tmp, "receipt.json")
        code, out = run(sys.executable, os.path.join(ROOT, "tools", "coal"), "verdict", "--build-dir", here, "--tree", tree, "-o", receipt, SHOWS)
        # The first cache is not used here either: both sides make their own images.
        check("a receipt from this build", code == 0 and "1 passed" in out, out)
        shutil.rmtree(os.path.join(cache, "coal-verdict"))
        shutil.rmtree(os.path.join(new, "tree-r%d" % python_suite.RECIPE))
        code, out = run(sys.executable, os.path.join(there, "tools", "coal"), "verify", receipt, "--build-dir", build, "--tree", tree)
        check("is computed again by the tools, kernel and images of the other build", code == 0 and out.startswith("SAME"), out)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("verdict_elsewhere_test: %s (%d failed)" % ("PASSED" if not failures else "FAILED", len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
