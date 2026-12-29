#!/usr/bin/env python3
"""Branches of a recorded session: fork a parent after step 2, start two children from the snapshot, give each different steps,
and replay every child alone five times. The guest's audit stream (and console) must be the same in every replay of a child.

    branch_test.py --build-dir BUILD [--replays N]

A child's bundle names its parent, holds the snapshot's sha256 and only its own steps. Needs a host admission slot (coaltest
takes one; the recorder holds it per QEMU run).
"""
import argparse
import glob
import os
import shutil
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "coal-gateway"))
sys.path.insert(0, os.path.join(HERE, "..", "testkit"))

FAILED = os.path.join(tempfile.gettempdir(), "branch-test-failed")
failures = []


def check(name, cond, detail=""):
    if cond:
        print("ok " + name, flush=True)
    else:
        failures.append(name)
        print("FAIL %s %s" % (name, detail), flush=True)


def first_logged(bundle):
    """The first event in QEMU's log after the snapshot was loaded (the kinds of 8.2: replay/replay-internal.h). Up to there every child has the
    same 28 bytes: header, host clock, init, reset, and the instruction count of the snapshot."""
    with open(os.path.join(bundle, "rr.bin"), "rb") as f:
        return f.read(29)[28]


CLOCK_TIMERS = 36          # checkpoint "timers of the VM's real-time clock": logged while the guest is held only if one was armed


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    ap.add_argument("--replays", type=int, default=5)
    a = ap.parse_args()
    from coal_gateway import recorder
    for old in glob.glob(os.path.join(tempfile.gettempdir(), "branch-test-*")):
        if old != FAILED and time.time() - os.path.getmtime(old) > 3600:
            shutil.rmtree(old, ignore_errors=True)
    dest = tempfile.mkdtemp(prefix="branch-test-")
    try:
        p = recorder.Session(a.build_dir, dest=dest)
        p.start()
        p.run("echo base > /tmp/state; seq 1 20 | wc -l")
        p.run("echo two >> /tmp/state; cat /tmp/state")
        p.run("echo only the parent sees this >> /tmp/state")
        pm = p.end()
        check("the parent recorded 3 steps", len(pm["steps"]) == 3)
        snap = recorder.fork_session(a.build_dir, pm["dir"], after_step=2)
        check("a snapshot was made after step 2 (content-addressed)", snap["after_step"] == 2 and os.path.basename(snap["file"]) == snap["sha256"] + ".bin")
        again = recorder.fork_session(a.build_dir, pm["dir"], after_step=2)
        check("forking twice gives a valid snapshot each time", os.path.exists(again["file"]))
        kids = []
        for name, steps in (("A", ["echo child A >> /tmp/state; cat /tmp/state", "cat /proc/uptime; echo A-second"]),
                            ("B", ["echo child B >> /tmp/state; cat /tmp/state; seq 1 5 | tail -n 1", "false"])):
            c = recorder.Session(a.build_dir, dest=dest, snapshot=snap)
            c.start()
            res = [c.run(x) for x in steps]
            m = c.end()                                          # replays once inside
            check("child %s ran its steps in the snapshot's state" % name,
                  "base" in res[0]["stdout"] and "two" in res[0]["stdout"] and "parent sees" not in res[0]["stdout"], res[0]["stdout"])
            check("child %s bundle: parent, snapshot hash, own steps only" % name,
                  m["parent"]["bundle"] == os.path.basename(pm["dir"]) and m["parent"]["after_step"] == 2
                  and m["snapshot_sha256"] == snap["sha256"] and len(m["steps"]) == 2 and m["steps"][0]["i"] == 1, str(m.get("parent")))
            check("child %s logged nothing before its guest ran" % name, first_logged(m["dir"]) != CLOCK_TIMERS,
                  "the snapshot was loaded with the clock-warp timer armed: its replays can stall (recorder._disarm_warp_timer)")
            kids.append((name, m))
        check("the children do not see each other", "child B" not in kids[0][1]["steps"][0]["stdout"] and "child A" not in kids[1][1]["steps"][0]["stdout"])
        for name, m in kids:
            ref = None
            for n in range(1, a.replays + 1):
                r = recorder.replay(a.build_dir, m["dir"])
                check("child %s replay %d identical (console, audit stream, instruction counts)" % (name, n), r["identical"], "; ".join(r["differences"]))
                key = [(st["i"], st["end_insn"], st["stdout"]) for st in r["steps"]]
                ref = ref or key
                check("child %s replay %d reports the same steps" % (name, n), key == ref)
        a_aud, b_aud = kids[0][1]["audit"], kids[1][1]["audit"]
        check("the two branches left different audit streams", a_aud != b_aud)
        m2 = recorder.load(kids[0][1]["dir"])
        m2["snapshot_sha256"] = "0" * 64
        recorder._write(kids[0][1]["dir"], m2)
        try:
            recorder.replay(a.build_dir, kids[0][1]["dir"])
            check("a bundle whose snapshot is missing is refused", False)
        except Exception as e:                   # noqa: BLE001
            check("a bundle whose snapshot is missing is refused", "snapshot" in str(e), str(e))
    except BaseException:
        for big in glob.glob(os.path.join(dest, "*", "rr.bin")):
            if os.path.getsize(big) > 64 << 20:
                os.remove(big)
        for big in glob.glob(os.path.join(dest, "snapshots", "*")):
            os.remove(big)
        shutil.rmtree(FAILED, ignore_errors=True)
        os.rename(dest, FAILED)
        print("branch_test: bundles kept in %s (rr.bin over 64 MiB and snapshots removed)" % FAILED, flush=True)
        raise
    else:
        shutil.rmtree(dest, ignore_errors=True)
    print("branch_test: %s (%d failed)" % ("PASSED" if not failures else "FAILED", len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
