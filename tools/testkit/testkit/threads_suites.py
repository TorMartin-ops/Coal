"""Thread, futex and event-API tests: static musl and glibc programs built on the host (tools/testkit/guest) and run in a guest."""
import os
import re
import subprocess

from .difftest_suites import Files
from .model import Test
from .qemu import GuestSpec

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(os.path.dirname(HERE), "guest")
BIN = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(HERE))), "build", "testkit-threads")
PROGRAMS = ["thr_pthread", "thr_smp", "thr_torture", "thr_uaccess", "sched_fair", "sched_alone", "sched_migrate", "bkl_pingpong", "pipe_writers", "sleep_spurious", "futex_fork", "tlb_cow", "tlb_unmap", "cpu_clock", "sig_corner", "fork_cost", "thr_events", "thr_kernel", "thr_stress", "mmap_file", "sec_regress", "fork_snapshot", "poll_wake", "preempt_model", "fpu_reap", "sig_install", "sync_umount", "sig_exit", "robust_stress", "fast_read", "cache_unlinked", "shm_detach"]
LIBCS = {"musl": ["musl-gcc"], "glibc": ["gcc"]}
BKL_WRAP = 20000                       # tickets between the boot CPU's first ticket and the wrap (coal.bkl_wrap=)
FLAGS = ["-static", "-O1", "-Wall", "-Wextra", "-Wno-unused-result", "-pthread"]


def _build(prog, libc):
    os.makedirs(BIN, exist_ok=True)
    out = os.path.join(BIN, "%s_%s" % (prog, libc))
    subprocess.run(LIBCS[libc] + FLAGS + ["-o", out, os.path.join(SRC, prog + ".c")], check=True)
    with open(out, "rb") as f:
        return f.read()


SERIAL_TAIL_LINES = 100                # PAYLOAD_LINES of guest/serial_tail.c
SERIAL_TAIL_LINE = re.compile(r"^serial_tail: line (\d\d) ([a-z]+)$", re.M)


def check_serial_tail(text):
    """Every payload line of serial_tail arrived once, whole and in order (a lost, doubled or cut line fails)."""
    got = [(int(n), fill) for n, fill in SERIAL_TAIL_LINE.findall(text.replace("\r", ""))]
    want = [(i, chr(ord("a") + i % 26) * (71 - len("serial_tail: line %02d " % i))) for i in range(SERIAL_TAIL_LINES)]
    if got != want:
        bad = next((i for i, (g, w) in enumerate(zip(got, want)) if g != w), min(len(got), len(want)))
        return "serial tail: %d of %d payload lines intact, first difference at line %d" % (
            sum(g == w for g, w in zip(got, want)), SERIAL_TAIL_LINES, bad)
    return None


def tests():
    out = []
    for prog in PROGRAMS:
        for libc in LIBCS:
            path = "/thr/%s_%s" % (prog, libc)
            files = Files(lambda p=prog, l=libc, g=path: {g: _build(p, l)})
            out.append(Test("threads", "%s_%s" % (prog, libc), guest=GuestSpec(argv=[path], files=files, budget_s=300),
                            deterministic=True, cost_s=8, tags=("guest", "threads"), needs=("qemu", "mtools", LIBCS[libc][0]),
                            expect=r"%s: \d+ checks, 0 failed" % prog, count=re.compile(r"(\d+) checks, \d+ failed")))
    for libc in LIBCS:                  # the serial tail written right before a power-off from a CPU other than the boot CPU
        path = "/thr/serial_tail_%s" % libc
        files = Files(lambda l=libc, g=path: {g: _build("serial_tail", l)})
        out.append(Test("threads", "serial_tail_%s" % libc, guest=GuestSpec(argv=[path], files=files, budget_s=300),
                        deterministic=True, cost_s=3, tags=("guest", "threads"), needs=("qemu", "mtools", LIBCS[libc][0]),
                        expect=r"serial_tail: \d+ checks, 0 failed", count=re.compile(r"(\d+) checks, \d+ failed"),
                        check=check_serial_tail))
    path = "/thr/thr_torture_musl"          # the fork/wait phase alone, 4 rounds: the quick reproducer of an SMP fork/wait bug
    files = Files(lambda g=path: {g: _build("thr_torture", "musl")})
    out.append(Test("threads", "thr_torture_fork_musl", guest=GuestSpec(argv=[path, "fork"], files=files, budget_s=300),
                    deterministic=True, cost_s=8, tags=("guest", "threads"), needs=("qemu", "mtools", "musl-gcc"),
                    expect=r"thr_torture: \d+ checks, 0 failed", count=re.compile(r"(\d+) checks, \d+ failed")))
    for libc in LIBCS:                  # stall dumps of a running system: the dumps print run queue state, so not deterministic
        path = "/thr/dump_live_%s" % libc
        files = Files(lambda l=libc, g=path: {g: _build("dump_live", l)})
        out.append(Test("threads", "dump_live_%s" % libc, guest=GuestSpec(argv=[path], files=files, budget_s=300),
                        deterministic=False, cost_s=8, tags=("guest", "threads"), needs=("qemu", "mtools", LIBCS[libc][0]),
                        expect=r"dump_live: \d+ checks, 0 failed", count=re.compile(r"(\d+) checks, \d+ failed")))
    for libc in LIBCS:                  # fork cost per libc: timing in the output, so not deterministic and off in CI (tag bench)
        path = "/thr/fork_cost_%s" % libc
        files = Files(lambda l=libc, g=path: {g: _build("fork_cost", l)})
        out.append(Test("threads", "fork_cost_time_%s" % libc, guest=GuestSpec(argv=[path, "time"], files=files, budget_s=300),
                        deterministic=False, cost_s=8, tags=("guest", "threads", "bench"), needs=("qemu", "mtools", LIBCS[libc][0]),
                        expect=r"fork_cost: \d+ checks, 0 failed", count=re.compile(r"(\d+) checks, \d+ failed")))
    path = "/thr/tlb_unmap_musl"        # shootdowns, IPIs and ack wait per munmap/mprotect, printed (not deterministic, bench tag)
    files = Files(lambda g=path: {g: _build("tlb_unmap", "musl")})
    out.append(Test("threads", "tlb_unmap_count_musl", guest=GuestSpec(argv=[path, "count"], files=files, budget_s=300),
                    deterministic=False, cost_s=8, tags=("guest", "threads", "bench"), needs=("qemu", "mtools", "musl-gcc"),
                    expect=r"tlb_unmap: \d+ checks, 0 failed", count=re.compile(r"(\d+) checks, \d+ failed")))
    path = "/thr/sched_fair_musl"       # a 24 MiB parent: each fork copies thousands of page table entries (preemption points in dup_mm)
    files = Files(lambda g=path: {g: _build("sched_fair", "musl")})
    out.append(Test("threads", "sched_fair_big_musl", guest=GuestSpec(argv=[path, "big"], files=files, budget_s=300),
                    deterministic=True, cost_s=8, tags=("guest", "threads"), needs=("qemu", "mtools", "musl-gcc"),
                    expect=r"sched_fair: \d+ checks, 0 failed", count=re.compile(r"(\d+) checks, \d+ failed")))
    path = "/thr/sched_fair_musl"       # the share the CPU-bound thread gets, printed (timing: not deterministic, bench tag)
    files = Files(lambda g=path: {g: _build("sched_fair", "musl")})
    out.append(Test("threads", "sched_fair_share_musl", guest=GuestSpec(argv=[path, "share"], files=files, budget_s=300),
                    deterministic=False, cost_s=8, tags=("guest", "threads", "bench"), needs=("qemu", "mtools", "musl-gcc"),
                    expect=r"sched_fair: \d+ checks, 0 failed", count=re.compile(r"(\d+) checks, \d+ failed")))
    for libc in LIBCS:                  # the lock's ticket counter wraps under contention (run with --smp 2 and 4); timing: not deterministic
        path = "/thr/bkl_wrap_%s" % libc
        files = Files(lambda l=libc, g=path: {g: _build("bkl_wrap", l)})
        out.append(Test("threads", "bkl_wrap_%s" % libc, guest=GuestSpec(argv=[path], files=files, budget_s=300, cmdline=["coal.bkl_wrap=%d" % BKL_WRAP]),
                        deterministic=False, cost_s=8, tags=("guest", "threads"), needs=("qemu", "mtools", LIBCS[libc][0]),
                        expect=r"bkl_wrap: \d+ checks, 0 failed", count=re.compile(r"(\d+) checks, \d+ failed")))
    for what, words in (("fast1", ["coal.fast1=1"]), ("locked", ["coal.bkl=read"])):      # the fast read at one CPU too, and put back under the lock
        path = "/thr/fast_read_musl"
        files = Files(lambda g=path: {g: _build("fast_read", "musl")})
        out.append(Test("threads", "fast_read_%s_musl" % what, guest=GuestSpec(argv=[path], files=files, budget_s=300, cmdline=words),
                        deterministic=True, cost_s=8, tags=("guest", "threads"), needs=("qemu", "mtools", "musl-gcc"),
                        expect=r"fast_read: \d+ checks, 0 failed", count=re.compile(r"(\d+) checks, \d+ failed")))
    for fs in ("ext2", "fat"):          # the same file mappings on the root file systems (an ext2 volume must pass e2fsck afterwards)
        for libc in LIBCS:
            path = "/thr/mmap_file_%s" % libc
            files = Files(lambda l=libc, g=path: {g: _build("mmap_file", l)})
            out.append(Test("threads", "mmap_file_%s_%s" % (fs, libc),
                            guest=GuestSpec(argv=[path, "/"], files=files, budget_s=300, profile="ide", memory_mb=128, fs=fs),
                            deterministic=True, cost_s=8, tags=("guest", "threads", fs), needs=("qemu", "mtools", "e2fsprogs", LIBCS[libc][0]),
                            expect=r"mmap_file: \d+ checks, 0 failed", count=re.compile(r"(\d+) checks, \d+ failed")))
    return out
