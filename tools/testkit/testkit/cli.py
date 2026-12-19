"""coaltest command line."""
import argparse
import concurrent.futures
import fcntl
import fnmatch
import json
import os
import shutil
import subprocess
import sys
import threading
import time

from . import build as buildmod
from . import changed, load, qemu, report, repro, runner, slots, suites
from .model import BAD

CI_TAGS_OFF = ("host-io", "network", "bench", "vsock", "long")


def parse(argv):
    ap = argparse.ArgumentParser(prog="coaltest", description="Coal OS tests: deterministic, isolated, no retries.")
    ap.add_argument("select", nargs="*", help="suite names, suite/test ids or test name globs")
    ap.add_argument("--all", action="store_true", help="every suite except the tests tagged long (use --tag long or name them)")
    ap.add_argument("--tag", action="append", default=[], help="only tests with this tag")
    ap.add_argument("--exclude-tag", action="append", default=[], help="skip tests with this tag")
    ap.add_argument("--changed", nargs="?", const="main", metavar="BASE",
                    help="suites for the paths touched in the working tree and since the merge base with BASE")
    ap.add_argument("--ci", action="store_true", help="CI profile: hermetic suites, --repeat 2, JSON and JUnit output")
    ap.add_argument("--list", action="store_true", help="list suites and tests with tags, devices and cost")
    ap.add_argument("--lint", action="store_true", help="check the registry against CMakeLists.txt")
    ap.add_argument("--slots", action="store_true", help="show the admission slots of this host")
    ap.add_argument("--repeat", type=int, default=1, metavar="N", help="run each test N times with the same seed and "
                    "require identical verdicts and outputs")
    ap.add_argument("--seeds", type=int, default=1, metavar="K", help="run each test with K different seeds")
    ap.add_argument("--seed", type=int, default=1, help="first seed (default 1)")
    ap.add_argument("-j", "--jobs", type=int, default=None, help="tests in parallel (default: admission slots)")
    ap.add_argument("--smp", type=int, default=1, metavar="N", help="guests with N CPUs (coal.smp=N, QEMU -smp N, MTTCG): not "
                    "deterministic, so verdicts only: no replay, no output comparison, no VM snapshots")
    ap.add_argument("--smp-profile", action="store_true", help="every guest test (and debug/guests_panic_mode) with --smp N (2 unless "
                    "given), verdicts only; the CI exclusions (network, bench, long...) apply")
    ap.add_argument("--io-delay", metavar="US[:SEED]", default=os.environ.get("COAL_IO_DELAY", ""),
                    help="guests boot with coal.iodelay=US[:SEED]: a virtio-blk request costs US microseconds of guest time (with SEED: "
                    "0..2*US, drawn per request) whatever the host needs for it, so a run that waits for the disk repeats exactly; "
                    "different values give different, repeatable interleavings of disk waits with the other tasks")
    ap.add_argument("--accel", choices=("auto", "tcg", "kvm"), default=os.environ.get("COAL_ACCEL") or "auto",
                    help="kvm is fast but not repeatable: determinism checks and replay are off. auto (the default, or "
                    "$COAL_ACCEL): kvm when /dev/kvm is usable, except for --ci, which stays deterministic on tcg")
    ap.add_argument("--build-dir", default=None, help="CMake build directory (default build/testkit)")
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument("--out", default=None, help="results directory (default build/testkit-results)")
    ap.add_argument("--json", metavar="FILE")
    ap.add_argument("--junit", metavar="FILE")
    ap.add_argument("--no-repro", action="store_true", help="do not record and replay failures (the logs of a failure are still saved)")
    ap.add_argument("--no-record", action="store_true", help="save the logs and inputs of a failure but skip the record/replay run")
    ap.add_argument("--resume", action="store_true", help="continue a run that was cut short (server restart, timeout): with the same --out, "
                    "the same git head, working tree and build, the tests that already have a verdict in OUT/done are not run again")
    ap.add_argument("--replay", metavar="BUNDLE", help="replay a repro bundle (add --gdb to attach gdb)")
    ap.add_argument("--gdb", action="store_true")
    return ap.parse_args(argv)


def select(args, all_suites):
    chosen = []
    pats = args.select
    if args.changed is not None:
        paths = changed.touched(suites.REPO, args.changed)
        hit = changed.suites_for(paths, all_suites)
        print("changed paths: %d; suites: %s" % (len(paths), ", ".join(s.name for s in hit) or "none"), file=sys.stderr)
        pats = pats + [s.name for s in hit]
    ci = args.ci
    for s in all_suites:
        for t in s.tests:
            tags = set(s.tags) | set(t.tags)
            take = args.all or ci
            if args.smp_profile and not pats:
                take = bool(t.guest) or t.id == "debug/guests_panic_mode"
            for p in pats:
                if p == s.name or p == t.id or fnmatch.fnmatch(t.name, p) or fnmatch.fnmatch(t.id, p):
                    take = True
            if not take:
                continue
            if "nightly" in tags and not any(p in (t.id, t.name) for p in pats):
                continue                  # nightly tests run only when named
            if (ci or args.smp_profile) and not args.select and tags & set(CI_TAGS_OFF):
                continue
            if args.all and not args.select and "long" in tags and "long" not in args.tag:
                continue                        # hours of guest time: only by name or --tag long
            if args.tag and not tags & set(args.tag):
                continue
            if tags & set(args.exclude_tag):
                continue
            chosen.append(t)
    return chosen


def listing(all_suites):
    for s in all_suites:
        print("%-12s %2d tests  ~%4.0f s  %s" % (s.name, len(s.tests), s.cost_s, s.doc))
        for t in s.tests:
            kind = "guest" if t.guest else ("host+qemu" if t.qemu else "host")
            det = "deterministic" if t.deterministic else "verdict-only"
            extra = "" if not t.guest else "  %s %dM" % (t.guest.profile, t.guest.memory_mb)
            print("    %-26s %-10s %-13s ~%3.0f s  tags=%s needs=%s%s" % (
                t.name, kind, det, t.cost_s, ",".join(t.tags) or "-", ",".join(t.needs) or "-", extra))


def sweep_stale_tmp(max_age_s=12 * 3600):
    """A run that was killed (server restart, timeout) leaves its private disk copy and work directory behind, 100 to 300 MB each:
    remove the ones nothing has touched for 12 hours."""
    import glob
    import shutil
    import tempfile

    now = time.time()
    for pat in ("coal-tk-*", "coalsuite-*", "coalguest-*", "fuzzseed-*"):
        for d in glob.glob(os.path.join(tempfile.gettempdir(), pat)):
            try:
                if os.path.isdir(d) and now - os.path.getmtime(d) > max_age_s:
                    shutil.rmtree(d, ignore_errors=True)
            except OSError:
                pass


class Saved:
    """A test result recorded by an earlier, cut-short run (--resume): only what the report needs."""

    def __init__(self, test, row):
        self.test, self.saved = test, row
        self.verdict, self.detail, self.bundle, self.diff = row["verdict"], row["detail"], row["bundle"], row["diff"]
        self.runs = []


def run_state(repo, args, ctx_settings, b):
    """What a recorded verdict depends on: the source (head and uncommitted changes), the build and the run settings."""
    def git(*a):
        try:
            return subprocess.run(["git", "-C", repo] + list(a), capture_output=True, text=True, timeout=60).stdout
        except (OSError, subprocess.SubprocessError):
            return ""
    import hashlib
    work = hashlib.sha256((git("diff", "HEAD") + git("status", "--porcelain")).encode()).hexdigest()[:16]
    return {"head": git("rev-parse", "HEAD").strip(), "working_tree": work, "kernel_sha256": b.kernel_sha, "disk_sha256": b.disk_sha,
            "fat_sha256": getattr(b, "fat_sha", ""), "settings": ctx_settings}


def done_path(out_dir, test_id):
    return os.path.join(out_dir, "done", test_id.replace("/", "__") + ".json")


_LOCKS = []                     # open lock files: held until this process ends, however it ends (the kernel drops the lock with the process)


def lock_dir(path, what):
    """One coaltest per build directory and per results directory: two of them rebuild the same disk image and kernel under each other (a guest
    that cannot mount its root) and write the same verdicts. A lock file that dies with its holder; the second one says who holds it."""
    os.makedirs(path, exist_ok=True)
    f = open(os.path.join(path, ".coaltest.lock"), "a+")
    try:
        fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        f.seek(0)
        print("coaltest: the %s %s is in use by coaltest pid %s (still running? a wrapper killed by `timeout` leaves its child behind: kill that pid)" % (
            what, path, f.read().strip() or "?"), file=sys.stderr)
        sys.exit(2)
    f.seek(0)
    f.truncate()
    f.write("%d\n" % os.getpid())
    f.flush()
    _LOCKS.append(f)



def main(argv=None):
    try:                        # die with the parent (a shell or `timeout` that is killed): no orphan keeps the build directory
        import ctypes, signal
        ctypes.CDLL(None, use_errno=True).prctl(1, signal.SIGTERM)       # PR_SET_PDEATHSIG
    except (OSError, AttributeError):
        pass
    args = parse(argv)
    sweep_stale_tmp()
    repo = suites.REPO
    if args.slots:
        print("slot dir %s, %d slots" % (slots.slot_dir(), slots.slot_count()))
        late = 0
        for st in slots.status():
            if not st["busy"]:
                print("  slot %d: free" % st["index"])
                continue
            held = st.get("held_s")
            print("  slot %d: busy pid %s held %s of %ds %s%s" % (
                st["index"], st.get("pid") or "?", "%dm%02ds" % divmod(int(held), 60) if held is not None else "?", st["lease_s"],
                st.get("label") or "", " | " + st["cmd"] if st.get("cmd") else ""))
            if st["overdue"]:
                late += 1
                print("  !! slot %d has been held past its declared maximum lease: kill pid %s if it is stuck" % (st["index"], st.get("pid")),
                      file=sys.stderr)
        return 2 if late else 0
    all_suites = suites.all_suites()
    if args.list:
        listing(all_suites)
        return 0
    if args.lint:
        unused, unknown = suites.orphans()
        for p in unused:
            print("guest program not covered by any test: %s" % p)
        for p in unknown:
            print("test refers to a program that is not built: %s" % p)
        return 1 if unused or unknown else 0
    if args.replay:
        script = os.path.join(args.replay, "replay.sh")
        return subprocess.call(["sh", script] + (["gdb"] if args.gdb else []))
    if args.accel == "auto":
        args.accel = "kvm" if os.access("/dev/kvm", os.R_OK | os.W_OK) and not args.ci else "tcg"
    elif args.accel == "kvm" and not os.access("/dev/kvm", os.R_OK | os.W_OK):
        print("--accel kvm: /dev/kvm is missing or not accessible", file=sys.stderr)
        return 2
    if args.ci:
        args.repeat = max(args.repeat, 2) if args.accel == "tcg" else 1
    if args.smp_profile and args.smp == 1:
        args.smp = 2
    tests = select(args, all_suites)
    qemu.IO_DELAY = args.io_delay
    if args.smp > 1:
        qemu.SMP = args.smp
        args.no_record = True
        for t in tests:
            t.deterministic = False
    if not tests:
        print("nothing selected; try --all, a suite name or --list", file=sys.stderr)
        return 2
    out_dir = os.path.abspath(args.out or os.path.join(repo, "build", "testkit-results"))
    lock_dir(out_dir, "results directory")
    build_dir = os.path.abspath(args.build_dir or os.path.join(repo, "build", "testkit"))
    needs_build = any(t.guest or t.qemu or t.cmd and any("{build}" in a for a in t.cmd) for t in tests)
    b = None
    t_start = time.monotonic()
    if needs_build:
        lock_dir(build_dir, "build directory")
        try:
            if args.no_build:
                k, d, f = (os.path.join(build_dir, n) for n in ("kernel.bin", "disk.pristine.img", "disk-fat.pristine.img"))
                b = buildmod.Build(build_dir, k, d, f, os.path.join(build_dir, "disk.img"), qemu.sha256_file(k),
                                   qemu.sha256_file(d), qemu.sha256_file(f))
            else:
                print("building into %s ..." % build_dir, file=sys.stderr)
                b = buildmod.build(repo, build_dir, os.path.join(out_dir, "build.log"))
        except (buildmod.BuildError, OSError) as e:
            print("build failed: %s" % e, file=sys.stderr)
            return 3
    else:
        b = buildmod.Build(build_dir, "", "", "", "", "", "")
    ctx = runner.Context(repo, b, out_dir, [args.seed + i for i in range(args.seeds)], args.repeat, args.accel,
                         repro=not args.no_repro and args.accel == "tcg")
    state = run_state(repo, args, {"repeat": ctx.repeat, "seeds": ctx.seeds, "accel": ctx.accel, "smp": args.smp, "ci": bool(args.ci),
                                   "no_record": bool(args.no_record)}, b)
    state_file = os.path.join(out_dir, "resume.json")
    saved = {}
    if args.resume and os.path.exists(state_file):
        with open(state_file) as f:
            old = json.load(f)
        if old != state:
            diff = [k for k in state if old.get(k) != state[k]]
            print("cannot resume %s: %s changed since the recorded run (%s); run without --resume" % (
                out_dir, ", ".join(diff), "; ".join("%s: %s -> %s" % (k, str(old.get(k))[:40], str(state[k])[:40]) for k in diff)),
                file=sys.stderr)
            return 2
        for t in tests:
            p = done_path(out_dir, t.id)
            if os.path.exists(p):
                with open(p) as f:
                    saved[t.id] = Saved(t, json.load(f))
    else:
        shutil.rmtree(os.path.join(out_dir, "done"), ignore_errors=True)
    os.makedirs(os.path.join(out_dir, "done"), exist_ok=True)
    with open(state_file, "w") as f:
        json.dump(state, f, indent=1, sort_keys=True)
    if saved:
        print("resuming: %d of %d tests already have a verdict from the earlier run (%s)" % (len(saved), len(tests), os.path.join(out_dir, "done")),
              file=sys.stderr)
    todo = [t for t in tests if t.id not in saved]
    jobs = args.jobs or slots.slot_count()
    print("%d tests, repeat %d, seeds %s, jobs %d, slots %d, host load scale %.1f, qemu icount %s" % (
        len(tests), ctx.repeat, ctx.seeds, jobs, slots.slot_count(), load.scale(), qemu.BASE_ICOUNT % ctx.shift),
        file=sys.stderr)
    if qemu.SMP > 1:
        probe = type("S", (), {"budget_s": 100})()
        print("smp %d on %d host cores: MTTCG, guest time is host time, guest budgets x%.1f (cap %.0f)" % (
            qemu.SMP, os.cpu_count() or 1, qemu.effective_budget(probe) / 100.0, qemu.SMP_BUDGET_CAP), file=sys.stderr)
    lock = threading.Lock()
    started = time.time()

    def one(t):
        r = runner.run_test(t, ctx)
        if runner.is_bad(r):
            ctx.lease().release()
            try:
                r.bundle = repro.make_bundle(t, ctx, r, os.path.join(out_dir, "repro"), started, record=ctx.repro and not args.no_record)
                kept = repro.keep_bundle(r.bundle, t, r)
                if kept:
                    r.detail += "  (kept: %s)" % kept
            except Exception as e:                      # a broken bundle must not hide the failure itself
                r.detail += "  (repro bundle failed: %s)" % e
        with lock:
            print("%-14s %-34s %s" % (r.verdict, t.id, r.detail), file=sys.stderr, flush=True)
        p = done_path(out_dir, t.id)                    # the verdict is kept as soon as it exists: a cut-short run can be resumed
        with open(p + ".tmp", "w") as f:
            json.dump(report.row(r), f, sort_keys=True)
        os.replace(p + ".tmp", p)
        return r

    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            fresh = dict(zip([t.id for t in todo], pool.map(one, todo)))
            results = [saved[t.id] if t.id in saved else fresh[t.id] for t in tests]
    except KeyboardInterrupt:
        print("interrupted", file=sys.stderr)
        return 130
    finally:
        ctx.release_all()
    wall = time.monotonic() - t_start
    print()
    print(report.table(results))
    print("total wall time %.1f s (%.1f min)" % (wall, wall / 60))
    meta = {"qemu": qemu.qemu_version(), "kernel_sha256": b.kernel_sha, "disk_sha256": b.disk_sha, "repeat": ctx.repeat,
            "seeds": ctx.seeds, "accel": ctx.accel, "icount": qemu.BASE_ICOUNT % ctx.shift, "wall_s": round(wall, 1),
            "slots": slots.slot_count(), "load_scale": load.scale()}
    json_path = args.json or (os.path.join(out_dir, "results.json") if args.ci else None)
    junit_path = args.junit or (os.path.join(out_dir, "junit.xml") if args.ci else None)
    if json_path:
        with open(json_path, "w") as f:
            f.write(report.to_json(results, meta))
    if junit_path:
        with open(junit_path, "w") as f:
            f.write(report.to_junit(results))
    return 1 if any(r.verdict in BAD for r in results) else 0
