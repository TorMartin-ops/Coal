#!/usr/bin/env python3
"""Context sync on a distro root, live: a host directory (a C project, a Python test dir with a vendored pytest, a git repository,
about 800 files) mounted in a running guest as /ctx/proj; git status, make with the distro gcc and python3 -m pytest run on it,
and only what they open is fetched.

    distro_context_test.py --build-dir BUILD

Asserts: correct outputs; the fetched set is a strict, small subset (counts and bytes are printed); a chunk that changed on the host
between the scan and the fetch is refused at once; guest writes do not reach the host; a task blocked in open() is woken by a signal
and by the agent dying (agentd killed mid-fetch; init restarts it). Needs a host admission slot (coaltest holds one).
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "coal-gateway"))
sys.path.insert(0, os.path.join(HERE, "..", "testkit"))

failures = []


def check(name, cond, detail=""):
    if cond:
        print("ok " + name, flush=True)
    else:
        failures.append(name)
        print("FAIL %s %s" % (name, str(detail)[:1500]), flush=True)


def put(root, rel, data):
    p = os.path.join(root, rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode())


def make_project(root):
    put(root, "csrc/calc.h", "int calc(int a, int b);\n")
    put(root, "csrc/util.h", "int scale(int v);\n")
    put(root, "csrc/calc.c", '#include "calc.h"\nint calc(int a, int b) { return a * b; }\n')
    put(root, "csrc/util.c", '#include "util.h"\nint scale(int v) { return v + 0; }\n')
    put(root, "csrc/main.c", '#include <stdio.h>\n#include "calc.h"\n#include "util.h"\nint main(void) { printf("calc=%d\\n", scale(calc(6, 7))); return 0; }\n')
    for n in ("a", "b", "c"):
        put(root, "csrc/unused_%s.c" % n, "int unused_%s(void) { return %d; }\n" % (n, ord(n)))
    put(root, "csrc/Makefile", "CC = gcc\napp: main.o calc.o util.o\n\t$(CC) -o app main.o calc.o util.o\n%.o: %.c\n\t$(CC) -O0 -c $<\nmain.o: calc.h util.h\ncalc.o: calc.h\nutil.o: util.h\n")
    for i in range(120):
        put(root, "docs/doc%03d.txt" % i, ("documentation line %d\n" % i) * 80)
    put(root, "pylib/calc.py", "def mul(a, b):\n    return a * b\n")
    put(root, "tests/test_calc.py", "import sys\nsys.path.insert(0, '/ctx/proj/pylib')\nimport calc\n\n\ndef test_mul():\n    assert calc.mul(6, 7) == 42\n\n\ndef test_zero():\n    assert calc.mul(0, 5) == 0\n")
    site = None
    for p in sys.path:
        if os.path.isdir(os.path.join(p, "_pytest")):
            site = p
            break
    if site is None:
        raise SystemExit("this host has no pytest to vendor into the test project")
    for pkg in ("_pytest", "pytest", "pluggy", "iniconfig", "packaging", "pygments"):
        for d, dirs, names in os.walk(os.path.join(site, pkg)):
            dirs[:] = [x for x in dirs if x != "__pycache__"]
            for n in names:
                if n.endswith((".py", ".typed")):
                    rel = os.path.relpath(os.path.join(d, n), site)
                    put(root, os.path.join("vendor", rel), open(os.path.join(d, n), "rb").read())
    if os.path.exists(os.path.join(site, "py.py")):         # pytest's shim for the old py library
        put(root, "vendor/py.py", open(os.path.join(site, "py.py"), "rb").read())
    for d, dirs, names in os.walk(root):                    # old files: git re-reads a file whose mtime is not older than its index (racily clean)
        for n in names:
            os.utime(os.path.join(d, n), (1700000000, 1700000000))
    env = {"PATH": "/usr/bin:/bin", "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@t", "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@t",
           "GIT_AUTHOR_DATE": "2026-01-01T00:00:00Z", "GIT_COMMITTER_DATE": "2026-01-01T00:00:00Z", "HOME": root}
    for cmd in (["git", "init", "-q", "."], ["git", "add", "-A"], ["git", "commit", "-q", "-m", "initial"]):
        subprocess.run(cmd, cwd=root, env=env, check=True, stdout=subprocess.DEVNULL)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    a = ap.parse_args()
    os.environ["COAL_BUILD_DIR"] = os.path.abspath(a.build_dir)
    from coal_gateway import context
    from coal_gateway.errors import ToolError
    from coal_gateway.machine import Machine
    from testkit import distro_suite

    work = tempfile.mkdtemp(prefix="distro-context-")
    m = None
    try:
        base = os.path.join(a.build_dir, "disk.pristine.img")
        img = distro_suite.image(base, ("bash", "coreutils", "git", "gcc", "python", "pystd"), 400)
        disk = os.path.join(work, "root.img")
        subprocess.run(["cp", "--sparse=always", img, disk], check=True)
        host = os.path.join(work, "host")
        proj = os.path.join(host, "proj")
        os.makedirs(proj)
        make_project(proj)
        before = context.scan(proj, roots=[host], allow=[".git/config"] if os.environ.get("CTX_ALLOW_GIT_CONFIG") else ())

        class DistroMachine(Machine):
            def build(self, clean=False, target=None, timeout=900):
                return True, ""

            def images(self):
                return os.path.join(self.build_dir, "kernel.iso"), disk

        m = DistroMachine()
        m.boot(memory_mb=768, timeout=180)
        ag = m.agent
        cm = context.ContextMounts(ag, roots=[host], cas=os.path.join(work, "cas"))

        def sh(cmd, t=300):
            r = ag.request("exec", timeout=t + 30, cmd="/usr/bin/bash -c '%s'" % cmd.replace("'", "'\\''"), timeout_ms=t * 1000)
            return r["exit_code"], r["stdout"]["text"], r["stderr"]["text"]

        info = cm.mount(proj, "proj")
        files = [e for e in before["entries"] if e["type"] == "file"]
        check("mounted: %d files, %d bytes (%d secret paths withheld)" % (info["files"], info["bytes"], info["denied"]),
              info["root_id"] == before["root_id"] and info["files"] >= 400, info)

        def fetched():
            st = cm.status("proj")
            return st["fetched"], st["fetched_bytes"]

        rc, out, err = sh("cd /ctx/proj && git status --porcelain; echo status=$?")
        f, fb = fetched()
        check("git status: clean tree", rc == 0 and out.strip() == "status=0", out + err)
        check("git status read only repository files, no working-tree file",
              all(p.startswith(".git/") for p in f), [p for p in f if not p.startswith(".git/")][:10])
        print("info git status fetched %d of %d files, %d of %d bytes" % (len(f), len(files), fb, info["bytes"]), flush=True)

        rc, out, err = sh("cd /ctx/proj/csrc && make 2>&1 && ./app")
        f, fb = fetched()
        want = {"csrc/Makefile", "csrc/main.c", "csrc/calc.c", "csrc/util.c", "csrc/calc.h", "csrc/util.h"}
        check("make with the distro gcc built the program", rc == 0 and "calc=42" in out, out + err)
        check("the sources make and gcc read were fetched", want <= set(f), sorted(want - set(f)))
        check("sources nobody opened were not", not any(p.startswith("csrc/unused_") for p in f), [p for p in f if "unused" in p])
        print("info after make: fetched %d of %d files, %d of %d bytes" % (len(f), len(files), fb, info["bytes"]), flush=True)

        rc, out, err = sh("cd /ctx/proj && PYTHONPATH=/ctx/proj/vendor PYTHONDONTWRITEBYTECODE=1 /usr/bin/python3.12 -m pytest -q -p no:cacheprovider tests 2>&1 | tail -5", 600)
        f, fb = fetched()
        check("python3 -m pytest (pytest itself fetched from the host tree) passed 2 tests", "2 passed" in out, out + err)
        check("tests were fetched", "tests/test_calc.py" in f and "pylib/calc.py" in f)
        vend = [p for p in f if p.startswith("vendor/")]
        total_vendor = len([e for e in files if e["path"].startswith("vendor/")])
        check("only part of the vendored packages was read", 0 < len(vend) < total_vendor, "%d of %d" % (len(vend), total_vendor))
        check("documentation nobody read was not fetched", not any(p.startswith("docs/") for p in f))
        print("info after pytest: fetched %d of %d files, %d of %d bytes (vendor %d of %d)" % (len(f), len(files), fb, info["bytes"], len(vend), total_vendor), flush=True)
        check("a strict subset: fewer than 40% of the files, fewer than 40% of the bytes", len(f) < 0.4 * len(files) and fb < 0.4 * info["bytes"], (len(f), len(files), fb, info["bytes"]))

        rc, out, err = sh("echo guest-only >> /ctx/proj/csrc/calc.c; cd /ctx/proj && git status --porcelain")
        with open(os.path.join(proj, "csrc", "calc.c")) as fh:
            hostcalc = fh.read()
        check("a guest write is visible to git in the guest and does not reach the host", "calc.c" in out and "guest-only" not in hostcalc, out + err)


        # --- write-back on the real tree: decided by content, the diff reviewed, then applied with a backup ---
        orig_test = open(os.path.join(proj, "tests", "test_calc.py"), "rb").read()
        rc, out, err = sh("printf 'Z' | dd of=/ctx/proj/tests/test_calc.py bs=1 seek=0 conv=notrunc 2>/dev/null; touch -d @1700000000 /ctx/proj/tests/test_calc.py; "
                          "stat -c '%s %Y' /ctx/proj/tests/test_calc.py")
        check("the edit keeps the size and the mtime", out.split() == [str(len(orig_test)), "1700000000"], out + err)
        d = cm.diff("proj")
        got = {c["path"]: c["status"] for c in d["changes"]}
        check("the diff finds the same-size edit with a restored mtime and the guest-only edit",
              got.get("tests/test_calc.py") == "modified" and got.get("csrc/calc.c") == "modified", str(sorted(got.items())[:12]))
        check("the build products are new files, untouched stubs are not in the diff", got.get("csrc/app") == "added" and not any(p.startswith("docs/") for p in got), str(sorted(got)[:12]))
        check("the diff shows the byte that changed", "Zmport sys" in d["diff"] or "+Z" in d["diff"], d["diff"][:400])
        rec = cm.apply("proj", d["diff_sha256"], paths=["tests/test_calc.py", "csrc/calc.c"], who="distro/context test")
        with open(os.path.join(proj, "tests", "test_calc.py"), "rb") as fh:
            applied = fh.read()
        with open(os.path.join(proj, "tests", "test_calc.py.coal-orig"), "rb") as fh:
            kept = fh.read()
        check("the host has the guest's bytes and the replaced file is kept", applied[:1] == b"Z" and applied[1:] == orig_test[1:] and kept == orig_test, "%r" % applied[:20])
        with open(os.path.join(proj, "csrc", "calc.c")) as fh:
            check("the guest-only line reached the host only through the apply", "guest-only" in fh.read() and len(rec["applied"]) == 2)

        put(proj, "docs/doc007.txt", ("doCumentation line 7\n") * 80)       # same size, other bytes: changed after the scan
        t0 = time.time()
        rc, out, err = sh("cat /ctx/proj/docs/doc007.txt | head -c 20; echo rc=$?", 60)
        rc2, out2, err2 = sh("cat /ctx/proj/docs/doc007.txt > /dev/null", 60)
        dt = time.time() - t0
        check("a chunk that changed on the host after the scan is refused (hash verification), without a long wait",
              rc2 != 0 and "doC" not in out and dt < 40, "%r %r %.1fs" % (out2, err2, dt))
        check("the host recorded why", any("changed" in e for e in cm.errors), cm.errors[:3])

        # a task blocked in open(): signals wake it
        gate = threading.Event()
        cm.hold = gate
        r = ag.request("spawn", cmd="/usr/bin/cat /ctx/proj/docs/doc020.txt > /dev/null")
        time.sleep(3)
        ag.request("job.signal", job_id=r["job_id"], sig=15)
        st = ag.request("job.wait", timeout=60, job_id=r["job_id"], wait_ms=30000)
        check("a process blocked in open() on a stub dies of SIGTERM (the wait is interruptible)", st.get("state") == "exited" and st.get("signal") in (15, "TERM", "SIGTERM") or st.get("exit_code") in (143, 0, 1), st)

        # agentd dies in the middle of a fetch: the blocked open fails, nobody sleeps for ever
        r = ag.request("spawn", cmd="/usr/bin/bash -c '/usr/bin/cat /ctx/proj/docs/doc030.txt > /dev/null; echo $? > /tmp/rc030'")
        time.sleep(3)
        procs = ag.request("sys.ps")["processes"]
        pid = next(p["pid"] for p in procs if p["name"].startswith("agentd"))
        try:
            ag.request("exec", timeout=10, cmd="kill -9 %d" % pid, timeout_ms=5000)
        except Exception:                                            # noqa: BLE001 - the link goes with agentd
            pass
        gate.set()
        cm.hold = None
        deadline = time.time() + 120
        up = False
        while time.time() < deadline:
            try:
                ag.connect()
                if ag.request("ping", timeout=5).get("pong"):
                    up = True
                    break
            except Exception:                                        # noqa: BLE001
                time.sleep(1)
        check("init restarted agentd", up)
        rc, out, err = sh("sleep 2; cat /tmp/rc030", 30) if up else (1, "", "")
        check("the open that was waiting when agentd died failed with an error (it did not sleep for ever)", out.strip() not in ("", "0"), out + err)
        if up:
            rc, out, err = sh("cat /ctx/proj/docs/doc031.txt > /dev/null; echo rc=$?", 60)
            check("with no agent a stub fails at once", "rc=0" not in out, out + err)
            check("stat and ls of the tree still work", sh("ls /ctx/proj/docs | head -3; stat /ctx/proj/docs/doc040.txt > /dev/null")[0] == 0)
    finally:
        if m:
            try:
                m.shutdown()
            except Exception:                                         # noqa: BLE001
                pass
        shutil.rmtree(work, ignore_errors=True)
    print("distro_context_test: %s (%d failed)" % ("PASSED" if not failures else "FAILED", len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
