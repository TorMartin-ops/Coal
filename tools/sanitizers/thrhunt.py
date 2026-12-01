#!/usr/bin/env python3
"""Hunts a hang in the thread tests: one debug-kernel guest runs the thread programs over and over with a short deadline.

  flock /tmp/coal-testkit/slots/0 thrhunt.py BUILD_DIR [--rounds N] [--deadline S] [--progs a,b] [--prefix kernel_test,sec_test]

On a test that fails or stops answering: NMI (the kernel dumps every thread), then the kernel log tail and /proc/stalldump are
printed and the exit status is 1. Exit 0 when every round passed."""
import argparse
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(REPO, "tools", "testkit"))
from coalguest import Guest, GuestDied  # noqa: E402
from testkit import threads_suites  # noqa: E402

PANIC = "coal.ubsan=panic coal.san=panic coal.lockdep=panic coal.kfence=100"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("build")
    ap.add_argument("--rounds", type=int, default=100)
    ap.add_argument("--deadline", type=float, default=60)
    ap.add_argument("--progs", default="thr_pthread_musl,thr_kernel_musl,thr_stress_musl")
    ap.add_argument("--prefix", default="")
    ap.add_argument("--cmdline", default=PANIC)
    a = ap.parse_args()
    sys.path.insert(0, HERE)
    import tempfile
    from testkit.qemu import with_files
    progs = [p for p in a.progs.split(",") if p]
    files = {}
    for p in progs:
        prog, libc = p.rsplit("_", 1)
        files["/thr/" + p] = threads_suites._build(prog, libc)
    disk = with_files(os.path.join(a.build, "disk.img"), files, os.path.join(tempfile.mkdtemp(prefix="thrhunt-"), "root.img"))
    g = Guest(a.build, cmdline=a.cmdline, disk=disk, extra_args=["-accel", "tcg,thread=single", "-icount", "shift=6,sleep=on"])
    g.boot()
    cmds = {"kernel_test": "/usr/bin/kernel_test", "sec_test": "/usr/bin/sec_test"}
    try:
        for name in [x for x in a.prefix.split(",") if x]:
            r = g.run(cmds[name], 400)
            print("prefix %s exit %s" % (name, r.get("exit_code")), flush=True)
        for rnd in range(a.rounds):
            for p in progs:
                t0 = time.monotonic()
                try:
                    g.run("rm -f /tmp/h.out /tmp/h.done; (/thr/%s > /tmp/h.out 2>&1; echo $? > /tmp/h.done) > /dev/null 2>&1 < /dev/null &" % p, 20)
                    ok, why, done = False, "no result in %d host seconds" % a.deadline, None
                    while time.monotonic() - t0 < a.deadline:           # host time: a hung guest does not burn guest minutes
                        time.sleep(1)
                        r = g.run("cat /tmp/h.done 2>/dev/null", 20)
                        done = "".join((r.get("stdout") or {}).get("text", "")).strip()
                        if done:
                            break
                    if done:
                        out = g.run("cat /tmp/h.out", 20)
                        out = "".join((out.get("stdout") or {}).get("text", ""))
                        ok = done == "0" and "0 failed" in out
                        why = "" if ok else "exit %s tail %s" % (done, out[-600:])
                except GuestDied as e:
                    ok, why = False, "guest died: %s" % str(e)[:300]
                print("round %d %s %s %.1fs" % (rnd, p, "ok" if ok else "FAIL", time.monotonic() - t0), flush=True)
                if not ok:
                    print(why)
                    try:
                        g.monitor("inject-nmi")
                    except OSError as e:
                        print("nmi failed", e)
                    time.sleep(3)
                    print("---- kernel log tail\n" + g.tail(250))
                    for c in ("cat /proc/meminfo", "ls /proc | wc -l"):
                        try:
                            print("----", c, "\n" + g.run(c, 10).get("stdout", {}).get("text", ""))
                        except GuestDied as e:
                            print("no answer:", str(e)[:100])
                    try:
                        print("---- stalldump\n" + g.run("cat /proc/stalldump", 10).get("stdout", {}).get("text", ""))
                    except GuestDied as e:
                        print("no stalldump:", str(e)[:100])
                    return 1
    finally:
        g.cleanup()
    return 0


sys.exit(main())
