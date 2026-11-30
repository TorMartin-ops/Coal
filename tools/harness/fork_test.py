#!/usr/bin/env python3
"""Whole-VM snapshot, restore and fork, end to end on a real guest (QEMU, TCG).

    fork_test.py --build-dir BUILD            the correctness checks (suite fork/vm)
    fork_test.py --build-dir BUILD --bench    1/4/16 children with CPython loaded in the parent; prints the numbers

Drives the gateway's Machine in-process, so it must run under a host admission slot (coaltest does that; by hand use
tools/testkit/coal_test.sh or take a slot yourself). Output lines "ok <name>" are what the testkit counts.
"""
import argparse
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "coal-gateway"))
sys.path.insert(0, os.path.join(HERE, "..", "testkit"))

failures = []
TIMINGS = []                  # "# ..." lines: kept out of stdout (they differ every run); written to <build>/fork-vm-timing.txt


def check(name, cond, detail=""):
    if cond:
        print("ok " + name, flush=True)
    else:
        failures.append(name)
        print("FAIL %s %s" % (name, detail), flush=True)


def diag(m):
    try:
        log = open(os.path.join(m.workdir, "com1.log"), errors="replace").read().splitlines()[-25:]
    except OSError as e:
        log = [repr(e)]
    print("# diagnostics for %s: running=%s stderr=%s\n# %s" % (m.workdir, m.running(), list(getattr(m, "qemu_stderr", [])),
                                                      "\n# ".join(log)), flush=True)


def sh(m, command, timeout_ms=60000):
    try:
        r = m.need_agent().request("exec", timeout=timeout_ms / 1000 + 15, cmd=command, timeout_ms=timeout_ms)
    except Exception:
        diag(m)
        raise
    return r.get("exit_code"), (r["stdout"]["text"] or "").strip()


def vmgen(m):
    code, out = sh(m, "cat /proc/vmgen")
    d = dict(line.split() for line in out.splitlines() if line.strip())
    return int(d.get("generation", -1)), int(d.get("restores", -1))


def make_machine(build, python):
    from coal_gateway.machine import Machine
    m = Machine()
    m.build_dir = build
    if python:
        from testkit import python_suite
        img = python_suite._image(os.path.join(build, "disk.img"))
        m.images = lambda: (os.path.join(build, "kernel.iso"), img)
    return m


def correctness(build):
    from coal_gateway import vmfork
    m = make_machine(build, False)
    try:
        t0 = time.monotonic()
        m.boot(forkable=True, memory_mb=256, timeout=120)
        TIMINGS.append("cold boot to agentd %.2fs" % (time.monotonic() - t0))
        g0, _ = vmgen(m)
        check("parent has /proc/vmgen", g0 == 0, "generation %d" % g0)

        sh(m, "echo disk-state > /var/state.txt && echo ram-state > /tmp/ram.txt && sync")
        code, pid = sh(m, "sleep 100000 >/dev/null 2>&1 & echo $!")
        code, out = sh(m, "ps | grep -c '^ *%s '" % pid)
        check("parent keeps its background process", out.strip() == "1", "%s: %s" % (pid, out))
        t = m.fork(4)
        kids = list(m.children.values())
        check("fork returns 4 children", len(kids) == 4, str(len(kids)))
        TIMINGS.append("fork 4: total %.2fs, pause+state %.2fs, children ready %s" % (
            t["total_s"], t["freeze_s"], ["%.2f" % x for x in t["child_ready_s"]]))

        randoms, gens = set(), set()
        for i, k in enumerate(kids):
            code, out = sh(k, "cat /var/state.txt /tmp/ram.txt")
            check("child %d sees the parent's disk and RAM state" % (i + 1), out.split() == ["disk-state", "ram-state"], out)
            code, out = sh(k, "ps | grep -c '^ *%s '" % pid)
            check("child %d still has the parent's process" % (i + 1), out.strip().isdigit() and int(out) >= 1, out)
            code, out = sh(k, "head -n 1 /dev/urandom | xxd -p")
            randoms.add(out)
            gens.add(vmgen(k)[0])
            code, out = sh(k, "date +%s")
            check("child %d clock is sane" % (i + 1), abs(int(out) - time.time()) < 30, "%s vs %d" % (out, time.time()))
            sh(k, "echo child-%d > /var/mine.txt && sync" % (i + 1))
        check("children draw different random numbers", len(randoms) == 4, str(randoms))
        check("children know they are clones", gens == {1}, str(gens))
        for i, k in enumerate(kids):
            code, out = sh(k, "cat /var/mine.txt; ls /var | grep -c mine")
            check("child %d sees only its own writes" % (i + 1), out.split() == ["child-%d" % (i + 1), "1"], out)

        ws = list(m.children)[1]
        m.branch_commit(ws)
        check("branch commit leaves no children", not m.children)
        code, out = sh(m, "cat /var/mine.txt")
        check("the committed child is the VM now", out == "child-2", out)
        check("committed generation", vmgen(m)[0] == 1)

        # the parent runs on while children exist; what it does after the fork is invisible to them, and the reverse
        m.fork(2)
        kid = list(m.children.values())[0]
        sh(m, "echo later > /var/later.txt; echo later > /tmp/later_ram.txt; sync")
        code, out = sh(kid, "ls /var /tmp | grep -c later")
        check("a running parent's later writes do not reach the children", out == "0", out)
        sh(kid, "echo kid > /var/kidonly.txt; sync")
        code, out = sh(m, "ls /var | grep -c kidonly")
        check("the children's writes do not reach the running parent", out == "0", out)
        # a child forks again
        kt = kid.fork(2)
        grand = list(kid.children.values())
        check("a child can fork (nested)", len(grand) == 2 and all(g.running() for g in grand), str(len(grand)))
        for i, g in enumerate(grand):
            code, out = sh(g, "cat /var/kidonly.txt; cat /var/mine.txt")
            check("grandchild %d sees the child's and the grandparent's state" % (i + 1), out.split() == ["kid", "child-2"], out)
        check("grandchildren are two generations past the parent", {vmgen(g)[0] for g in grand} == {m.generation + 2}, str([vmgen(g) for g in grand]))
        kid.branch_commit(list(kid.children)[1])
        code, out = sh(kid, "cat /var/kidonly.txt")
        check("committing inside a child", out == "kid", out)
        for k in m.children.values():
            sh(k, "echo aborted > /var/aborted.txt")
        m.branch_abort()
        code, out = sh(m, "ls /var | grep -c aborted; cat /var/mine.txt")
        check("abort discards the children's writes", out.split() == ["0", "child-2"], out)
        check("abort leaves no children", not m.children and m.branch is None)
        code, out = sh(m, "cat /var/later.txt")
        check("the parent kept what it wrote while the branch was open", out == "later", out)

        # a branch nobody uses is aborted by itself
        os.environ["COAL_FORK_IDLE_S"] = "3"
        m.fork(1, pause_parent=True)
        check("idle branch: opened", len(m.children) == 1)
        deadline = time.monotonic() + 30
        while m.branch is not None and time.monotonic() < deadline:
            time.sleep(0.5)
        os.environ.pop("COAL_FORK_IDLE_S")
        check("idle branch: aborted by the watchdog", m.branch is None and not m.children)
        code, out = sh(m, "cat /var/later.txt")
        check("idle branch: the paused parent runs again", out == "later", out)
        code, out = sh(m, "date +%s")
        check("parent clock sane after abort", abs(int(out) - time.time()) < 30, out)

        d = m.vm_snap_dir("t1")
        m.vm_snapshot("t1")
        sh(m, "echo after > /var/after.txt; rm /tmp/ram.txt; sync")
        t1 = time.monotonic()
        m.vm_restore("t1")
        TIMINGS.append("restore to agentd %.2fs" % (time.monotonic() - t1))
        code, out = sh(m, "ls /var | grep -c after; cat /tmp/ram.txt")
        check("restore brings back RAM and disk", out.split() == ["0", "ram-state"], out)
        check("restore bumps the generation", vmgen(m)[0] == 2, str(vmgen(m)))
        code, out = sh(m, "date +%s")
        check("clock after restore", abs(int(out) - time.time()) < 30, out)
        del d, vmfork
    finally:
        m.shutdown()
    return not failures


def bench(build):
    from coal_gateway import vmfork
    import builtins
    real_print = builtins.print
    log = open(os.path.join(build, "fork-bench.txt"), "w")

    def print(*a, **k):                     # noqa: A001  the numbers also go to <build>/fork-bench.txt
        real_print(*a, **k)
        real_print(*a, file=log, flush=True)
    print("children  total_s  pause_s  ready_median_s  ready_max_s  parent_RSS_MB  family_PSS_MB  per_child_PSS_MB")
    for n in (1, 4, 16):
        m = make_machine(build, True)
        try:
            t0 = time.monotonic()
            m.boot(forkable=True, memory_mb=512, timeout=180)
            cold = time.monotonic() - t0
            sh(m, "/py/bin/python3 -c \"import sys; x=bytearray(24*1024*1024); print(sys.version_info[:2])\"")
            sh(m, "/py/bin/python3 -c \"import time; x=bytearray(24*1024*1024); time.sleep(100000)\" >/dev/null 2>&1 &")
            time.sleep(2)
            parent_rss = vmfork.pss_kb(m.proc.pid)["rss"] // 1024
            t = m.fork(n)
            kids = list(m.children.values())
            ready = sorted(t["child_ready_s"])
            pss = [vmfork.pss_kb(k.proc.pid)["pss"] // 1024 for k in kids]
            fam = sum(pss) + vmfork.pss_kb(m.proc.pid)["pss"] // 1024
            print("%8d  %7.2f  %7.2f  %14.2f  %11.2f  %13d  %13d  %16.1f" % (
                n, t["total_s"], t["freeze_s"], ready[len(ready) // 2], ready[-1], parent_rss, fam, sum(pss) / len(pss)), flush=True)
            if n == 1:
                print("# cold boot to agentd %.2fs (python image, 512 MB)" % cold)
            m.branch_abort()
            if n == 1:
                t1 = time.monotonic()
                m.vm_snapshot("bench")
                print("# snapshot save %.2fs" % (time.monotonic() - t1))
                t1 = time.monotonic()
                m.vm_restore("bench")
                print("# restore from warm snapshot to agentd %.2fs" % (time.monotonic() - t1))
        finally:
            m.shutdown()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    ap.add_argument("--bench", action="store_true")
    a = ap.parse_args()
    os.environ["COAL_BUILD_DIR"] = a.build_dir
    if a.bench:
        bench(a.build_dir)
        return 0
    ok = correctness(a.build_dir)
    with open(os.path.join(a.build_dir, "fork-vm-timing.txt"), "w") as f:
        f.write("\n".join(TIMINGS) + "\n")
    print("fork_test: %s (%d failed)" % ("PASSED" if ok else "FAILED", len(failures)))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
