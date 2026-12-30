#!/usr/bin/env python3
"""The release archive (tools/release/make_release.py) works on a host without a compiler, and a receipt is the same as from the build.

    release_test.py --build-dir BUILD

Packs twice, unpacks, and runs the unpacked tools with a PATH that has no gcc, cmake, nasm or strip and with an empty cache."""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path[:0] = [HERE, os.path.join(ROOT, "tools", "coal-gateway"), os.path.join(ROOT, "tools", "testkit")]
from verdict_test import check, failures, write  # noqa: E402

TOOLS = ("sh python3 env cp mv dirname readlink git debugfs mke2fs e2fsck setpriv qemu-system-x86_64 qemu-system-x86_64-microvm qemu-img uname ls cat "
         "grep sed rm mkdir mktemp printf").split()


class Mcp:
    def __init__(self, command, env):
        self.p, self.n = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=env), 0
        self.ask("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "t", "version": "0"}})
        self.send({"method": "notifications/initialized"})

    def send(self, m):
        self.p.stdin.write(json.dumps(dict(m, jsonrpc="2.0")) + "\n")
        self.p.stdin.flush()

    def ask(self, method, params):
        self.n += 1
        self.send({"id": self.n, "method": method, "params": params})
        for line in self.p.stdout:
            m = json.loads(line)
            if m.get("id") == self.n:
                return m
        return {}

    def tool(self, name, **args):
        r = self.ask("tools/call", {"name": name, "arguments": args}).get("result", {})
        return "\n".join(c.get("text", "") for c in r.get("content", []))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    build = os.path.abspath(ap.parse_args().build_dir)
    tmp = tempfile.mkdtemp(prefix="coal-release-test-")
    try:
        made = []
        for d in ("one", "two"):
            subprocess.run([sys.executable, os.path.join(ROOT, "tools/release/make_release.py"), "--build-dir", build, "--out", os.path.join(tmp, d), "--allow-dirty"], check=True)
            made.append(open(os.path.join(tmp, d, "SHA256SUMS")).read())
        check("packed twice, the same archive", made[0] == made[1], made)
        name = made[0].split()[1]
        with tarfile.open(os.path.join(tmp, "one", name)) as t:
            names = t.getnames()
            t.extractall(tmp, filter="data")
        top = os.path.join(tmp, name[:-len(".tar.gz")])
        check("no kernel.iso (GRUB is GPL) and no cached files", not [n for n in names if n.endswith((".iso", ".pyc"))])
        texts = os.listdir(os.path.join(top, "licenses"))
        check("license texts are in it", len(texts) >= 20 and os.path.exists(os.path.join(top, "THIRD_PARTY.md")), texts)
        with open(os.path.join(top, "build", "kernel.bin"), "rb") as f:
            check("no path of the build host in the kernel", os.fsencode(ROOT) not in f.read())

        path = os.path.join(tmp, "bin")
        os.mkdir(path)
        for x in TOOLS:
            real = shutil.which(x) or shutil.which(x, path="/usr/sbin:/sbin")
            if real:
                os.symlink(real, os.path.join(path, x))
        env = {k: v for k, v in os.environ.items() if not k.startswith("COAL_") or k.startswith("COAL_TESTKIT")}
        env.update(PATH=path, XDG_CACHE_HOME=os.path.join(tmp, "cache"), HOME=os.path.join(tmp, "home"))
        tree, coal = os.path.join(tmp, "tree"), os.path.join(top, "coal")
        write(tree, {"m.py": "def f():\n    return 3\n", "test_m.py": "import m\n\n\ndef test_f():\n    assert m.f() == 3\n"})
        case = ["--tree", tree, "python3 -m pytest -q"]

        def run(who, *args, **kw):
            return subprocess.run([who] + list(args), capture_output=True, text=True, **kw)
        r1, r2 = os.path.join(tmp, "release.json"), os.path.join(tmp, "source.json")
        r = run(coal, "verdict", "-o", r1, *case, env=env)
        check("a verdict without a compiler", r.returncode == 0 and "1 passed" in r.stdout, r.stdout + r.stderr)
        r = run(sys.executable, os.path.join(ROOT, "tools", "coal"), "verdict", "--build-dir", build, "-o", r2, *case)
        check("the receipt is byte for byte that of the build", r.returncode == 0 and open(r1).read() == open(r2).read(), r.stderr)
        r = run(coal, "verify", r2, "--tree", tree, env=env)
        check("the release checks a receipt of the build", r.returncode == 0 and r.stdout.startswith("SAME"), r.stdout + r.stderr)

        m = Mcp([os.path.join(top, "coal-mcp")], env)
        try:
            said = m.tool("coal_boot")
            check("the MCP server boots without a compiler", "boot" in said.lower() and "cmake" not in said, said)
            check("a command runs", "x86_64" in m.tool("coal_run", command="uname -m"))
            said = m.tool("coal_fork", count=2)
            check("a fork needs no compiler", "C compiler" not in said and "cannot" not in said, said[:600])
        finally:
            m.p.stdin.close()
            m.p.wait(30)
        same = open(os.path.join(top, "build", "disk.img"), "rb").read() == open(os.path.join(top, "build", "disk.pristine.img"), "rb").read()
        check("the image of the release is not written to", same)

        image = os.path.join(top, "build", "verdict-python.img")
        with open(image, "r+b") as f:
            f.seek(4096 * 1000)
            b = f.read(1)
            f.seek(4096 * 1000)
            f.write(bytes([b[0] ^ 1]))
        r = run(coal, "verdict", *case, env=env)
        check("a damaged image is refused", r.returncode == 2 and "is damaged" in r.stdout + r.stderr, r.stdout + r.stderr)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
