#!/usr/bin/env python3
"""Entry points of the debug-kernel suites for tools/testkit.

  kit.py guests              every guest test program on the debug kernel, sanitizers in panic mode
  kit.py selftest            the 21 deliberate bugs, each must be reported
  kit.py race                the preemption race checker's kernel on a selection of thread tests (docs/testing/racecheck.md)
  kit.py fuzz [SECONDS]      fixed-seed fuzz run from the committed seed corpus; fails on a finding not in known_crashes.txt
  kit.py nightly [MINUTES]   a longer campaign in 9 minute chunks (takes the host slot itself, per chunk)

The debug build goes to $COAL_DEBUG_BUILD (default build/debug) and is rebuilt incrementally. Exit status 0 means pass.
"""
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
PANIC = "coal.ubsan=panic coal.san=panic coal.lockdep=panic coal.kfence=100"
SEED = 20260101


def ensure_build():
    d = os.environ.get("COAL_DEBUG_BUILD") or os.path.join(REPO, "build", "debug")
    os.makedirs(d, exist_ok=True)
    for cmd in (["cmake", "-S", os.path.join(REPO, "src", "CoalOS"), "-B", d, "-DCOAL_PROFILE=test"],
                ["cmake", "--build", d, "-j", str(os.cpu_count() or 2)]):
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if p.returncode:
            print(p.stdout[-2000:])
            sys.exit("debug build failed")
    return d


def guests():
    sys.path.insert(0, HERE)
    import suite
    sys.path.insert(0, os.path.join(REPO, "tools", "testkit"))
    from testkit import threads_suites
    files, extra = {}, []
    for prog in threads_suites.PROGRAMS:        # the thread, futex and event programs, musl and glibc builds
        for libc in threads_suites.LIBCS:
            path = "/thr/%s_%s" % (prog, libc)
            files[path] = threads_suites._build(prog, libc)
            extra.append(("%s_%s" % (prog, libc), path, 900 if prog in ("thr_stress", "thr_uaccess", "thr_torture", "tlb_cow", "fpu_reap", "cache_unlinked") else 300, "0 failed"))   # guest seconds: the debug kernel runs the stack tests slowly, and fpu_reap sleeps across thousands of thread exits
    files["/thr/stall_demo"] = threads_suites._build("stall_demo", "musl")      # deadlocks on purpose: the stall dump must name both owners
    extra.append(("stall_demo", "/thr/stall_demo", 120, "0 failed"))
    only = [n for n in os.environ.get("COAL_KIT_ONLY", "").split(",") if n]      # development aid: run just these (a failure to chase)
    res = suite.run_suite(ensure_build(), cmdline=PANIC, extra=extra, files=files, only=only or None)
    for t in res["tests"]:
        print("%s %s (%.1f s)" % ("ok  " if t["ok"] else "FAIL", t["name"], t["seconds"]))
        if not t["ok"]:
            print("     exit %s signal %s%s" % (t.get("exit_code"), t.get("signal"), " (timed out)" if t.get("timed_out") else ""))
            if t.get("host_timeout"):                 # coaltest reports the run as TIMEOUT, not FAIL
                print("COALTEST-VERDICT: TIMEOUT %s: the guest stopped answering (host-side limit)" % t["name"])
            print(t.get("tail", ""))
            if t.get("kernel_tail"):
                print("--- kernel log\n" + t["kernel_tail"])
    for line in res["kernel_reports"]:
        print("REPORT", line)
    if res.get("error"):
        print("ERROR", res["error"])
    return 0 if res["passed"] else 1


def selftest():
    p = subprocess.run([sys.executable, os.path.join(HERE, "selftest.py"), ensure_build()], capture_output=True, text=True)
    try:
        d = json.loads(p.stdout)
    except ValueError:
        print(p.stdout[-1500:], p.stderr[-1500:])
        return 1
    for c in d.get("cases", []):
        print("%s %s" % ("ok  " if c["ok"] else "FAIL", c["name"]))
    return 0 if d.get("passed") else 1


# Tests in which tasks meet in the kernel and that finish on the checker's kernel (those that calibrate a sweep on time do not).
RACE_SELECT = ("thr_pthread_musl,thr_torture_musl,pipe_writers_musl,futex_fork_musl,sig_corner_musl,sched_migrate_glibc,poll_wake_musl,"
               "sync_umount_musl,sig_install_musl,sig_exit_musl,preempt_model_musl,cpu_clock_musl")


# Of those, the tests whose own verdict counts on the checker's kernel: each checks the effect of a race (a lost wake-up, a lost
# signal, a half-installed action, a freed super block) and none measures time. cpu_clock does, and fails there.
RACE_VERDICT = ("thr_pthread_musl,thr_torture_musl,pipe_writers_musl,futex_fork_musl,sig_corner_musl,sched_migrate_glibc,poll_wake_musl,"
                "sync_umount_musl,sig_install_musl,sig_exit_musl,preempt_model_musl")


def race():
    """The race checker's kernel ($COAL_RACE_BUILD, default build/race) on tests in which tasks meet in the kernel, seed 1. Fails on a
    report that tools/sanitizers/racecheck_known.txt does not list, on a guest without a result, and on a FAIL of a RACE_VERDICT test."""
    d = os.environ.get("COAL_RACE_BUILD") or os.path.join(REPO, "build", "race")
    out = tempfile.mkdtemp(prefix="coalrace-")
    return subprocess.call([sys.executable, os.path.join(HERE, "racecheck.py"), "run", d, "--out", out,
                            "--select", os.environ.get("COAL_RACE_SELECT", RACE_SELECT),
                            "--verdict", os.environ.get("COAL_RACE_VERDICT", RACE_VERDICT)])


def fuzz(seconds):
    out = tempfile.mkdtemp(prefix="coalfuzz-")
    fz = os.path.join(REPO, "tools", "fuzz")
    return subprocess.call([sys.executable, os.path.join(fz, "fuzz.py"), "--build", ensure_build(), "--out", out,
                            "--seconds", str(seconds), "--seed", str(SEED), "--seed-corpus", os.path.join(fz, "corpus"),
                            "--known", os.path.join(fz, "known_crashes.txt")])


def nightly(minutes):
    fz = os.path.join(REPO, "tools", "fuzz")
    out = os.environ.get("COAL_FUZZ_OUT") or os.path.join(REPO, "build", "fuzz-nightly")
    return subprocess.call([sys.executable, os.path.join(fz, "campaign.py"), "--build", ensure_build(), "--out", out,
                            "--minutes", str(minutes), "--seed-corpus", os.path.join(fz, "corpus"),
                            "--known", os.path.join(fz, "known_crashes.txt")])


if __name__ == "__main__":
    cmd = sys.argv[1] if len(sys.argv) > 1 else ""
    arg = float(sys.argv[2]) if len(sys.argv) > 2 else None
    if cmd == "guests":
        sys.exit(guests())
    if cmd == "selftest":
        sys.exit(selftest())
    if cmd == "race":
        sys.exit(race())
    if cmd == "fuzz":
        sys.exit(fuzz(int(arg or 300)))
    if cmd == "nightly":
        sys.exit(nightly(arg or 60))
    sys.exit(__doc__)
