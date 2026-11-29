"""Dynamically linked programs, run in a guest: the kernel maps the program and its interpreter (ld-musl or ld-linux), the
loader maps the libraries, relocates, sets up TLS and runs constructors. Programs are built on the host with musl-gcc and gcc;
the interpreter and libc are copied from the host (musl: /lib/ld-musl-x86_64.so.1, which is also libc.so; glibc: ld-linux and
libc.so.6 under the names a loader looks for without ld.so.cache)."""
import os
import re
import subprocess

from .difftest_suites import Files
from .model import Test
from .qemu import GuestSpec

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(os.path.dirname(HERE), "guest")
BIN = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(HERE))), "build", "testkit-dynamic")
PROGRAMS = ["dyn_basic"]
LIBCS = {
    "musl": {"cc": ["musl-gcc"], "link": [], "libs": {"/lib/ld-musl-x86_64.so.1": "/lib/ld-musl-x86_64.so.1"}},
    "glibc": {"cc": ["gcc"], "link": ["-ldl"],
              "libs": {"/lib64/ld-linux-x86-64.so.2": "/lib64/ld-linux-x86-64.so.2",
                       "/lib/x86_64-linux-gnu/libc.so.6": "/lib/x86_64-linux-gnu/libc.so.6"}},
}
FLAGS = ["-O1", "-Wall", "-Wextra", "-Wno-unused-result", "-pthread", "-rdynamic"]


def _read(path):
    with open(os.path.realpath(path), "rb") as f:
        return f.read()


def _build(prog, libc):
    """The guest files of one program: program, shared object, interpreter and libc."""
    c = LIBCS[libc]
    os.makedirs(BIN, exist_ok=True)
    exe, so = (os.path.join(BIN, "%s_%s" % (n, libc)) for n in (prog, "plugin"))
    subprocess.run(c["cc"] + FLAGS + ["-o", exe, os.path.join(SRC, prog + ".c")] + c["link"], check=True)
    subprocess.run(c["cc"] + ["-shared", "-fPIC", "-O1", "-Wall", "-o", so + ".so", os.path.join(SRC, "dyn_plugin.c")], check=True)
    files = {"/dyn/%s/%s" % (libc, prog): _read(exe), "/dyn/%s/dyn_plugin.so" % libc: _read(so + ".so")}
    for guest, host in c["libs"].items():
        files[guest] = _read(host)
    return files


def tests():
    out = []
    for prog in PROGRAMS:
        for libc, c in LIBCS.items():
            files = Files(lambda p=prog, l=libc: _build(p, l))
            out.append(Test("dynamic", "%s_%s" % (prog, libc),
                            guest=GuestSpec(argv=["/dyn/%s/%s" % (libc, prog)], files=files, budget_s=300),
                            deterministic=True, cost_s=8, tags=("guest", "dynamic"), needs=("qemu", "mtools", c["cc"][0]),
                            expect=r"%s: \d+ checks, 0 failed" % prog, count=re.compile(r"(\d+) checks, \d+ failed")))
    return out
