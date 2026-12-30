"""The registry: every suite and every test of Coal OS, in one place.

Guest programs are discovered from CMakeLists.txt and checked against the table below (see `orphans`), so a new
user-space test program cannot be forgotten. Host tests under tools/*/tests are discovered by file name.
"""
import glob
import os
import re

from . import difftest_suites, distro_suite, dynamic_suites, python_suite, threads_suites
from .model import Suite, Test
from .qemu import GuestSpec

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
SRC = "src/CoalOS"
CHECKS = re.compile(r"(\d+) checks, \d+ failed")
UNITTEST = re.compile(r"^Ran (\d+) tests?", re.M)
OK_LINES = re.compile(r"^ok  ", re.M)
SH = "/bin/sh"

# guest program name (as in add_user_program) -> why it is not a test of its own
NOT_TESTS = {"coalbox": "applet multi-call binary", "init": "PID 1", "shell": "installed as /bin/sh", "snake": "game",
             "agentd": "exercised by the gateway suites", "coalbench": "bench suite", "coalbench_null": "bench helper",
             "ksan_test": "debug kernel only: run by the debug suite", "fuzz_executor": "debug kernel only: the fuzzer's guest",
             "ext2_crash": "the workload of ext2/crash_qemu", "ext2_verify": "the reader of ext2/crash_qemu",
             "ext2_walk": "driven by ext2/xcheck", "ext2_full": "run on a small image by guest/ext2_full"}


def oom_rounds(text):
    """The OOM killer logs one line per round, 20 rounds (the kernel log goes to COM1 with the test output)."""
    n = text.count("killing pid")
    return None if n == 20 else "the OOM killer logged %d lines, expected 20" % n


def nobody_killed(text):
    """All of it fits once the caches give their memory back, so the OOM killer has no business here."""
    n = text.count("killing pid")
    return None if n == 0 else "the OOM killer killed %d processes" % n


def _small_image(base):
    """The base disk's files on an 8 MiB volume with 1 KiB blocks and few inodes, so that it fills quickly."""
    from . import ext2img
    return ext2img.derived(base, "small-8m", size_mib=8, block_size=1024, inode_ratio=4096)


def guest(name, argv, expect=None, memory=128, profile="virtio", budget=120, cost=1.0, tags=(), fs="ext2", image=None,
          cmdline=(), **kw):
    return Test("guest", name, guest=GuestSpec(argv=argv, memory_mb=memory, profile=profile, budget_s=budget, fs=fs, image=image,
                                               cmdline=list(cmdline)),
                deterministic=kw.pop("deterministic", True), cost_s=cost, tags=("guest",) + tuple(tags),
                needs=("qemu", "e2fsprogs") if fs == "ext2" else ("qemu", "mtools"),
                expect=expect, count=kw.pop("count", CHECKS), **kw)


def host(suite, name, cmd, cost=5.0, tags=(), count=UNITTEST, qemu=False, deterministic=False, needs=(), env=None, **kw):
    return Test(suite, name, cmd=cmd if cmd[0] == "{sh}" else ["{py}"] + cmd, cost_s=cost, tags=tuple(tags), count=count, qemu=qemu,
                deterministic=deterministic, needs=(("qemu", "cmake") if qemu else ()) + tuple(needs),
                env=env or {}, **kw)


def guest_tests():
    return [
        guest("hello", ["/usr/bin/hello"], expect=r"Hello, Coal OS!", count=None, tags=("smoke",)),
        guest("abi_test", ["/usr/bin/abi_test"], expect=r"abi_test: all passed", count=OK_LINES),
        guest("syscall_test", ["/usr/bin/syscall_test"], expect=r"48 checks, 0 failed", cost=1),
        guest("libc_test", ["/usr/bin/libc_test"], expect=r"libc_test: .* 0 failed|atexit handler ran", count=None),
        guest("fault_test", ["/usr/bin/fault_test"], expect=r"fault_test: \d+ checks, 0 failed"),
        guest("fs_stress", ["/usr/bin/fs_stress", "quick"], expect=r"fs_stress: \d+ checks, 0 failed", cost=2),
        guest("fs_stress_ext2", ["/usr/bin/fs_stress", "quick", "/var"], expect=r"fs_stress: \d+ checks, 0 failed", cost=3,
              tags=("ext2",)),
        guest("ext2_test", ["/usr/bin/ext2_test"], expect=r"ext2_test: \d+ checks, 0 failed", cost=3, budget=600, tags=("ext2",)),
        # the same tests with a dentry cache of 16 names: inodes leave memory right after the last close, their pages stay
        guest("ext2_test_evict", ["/usr/bin/ext2_test"], expect=r"ext2_test: \d+ checks, 0 failed", cost=4, budget=600,
              tags=("ext2",), cmdline=("coal.dcache=16",)),
        guest("fs_stress_evict", ["/usr/bin/fs_stress", "quick", "/var"], expect=r"fs_stress: \d+ checks, 0 failed", cost=3,
              tags=("ext2",), cmdline=("coal.dcache=16",)),
        # the same tests with disk requests of a fixed, seeded guest time (coal.iodelay): one repeatable interleaving of the
        # program with the flusher and with its own syncing child, at a setting where a deletion that write-back delays fails
        # three checks (the two of test_statfs_and_sync and test_delete_frees_at_once); it repeats bit for bit on any host
        guest("ext2_test_iodelay", ["/usr/bin/ext2_test"], expect=r"ext2_test: \d+ checks, 0 failed", cost=5, budget=600,
              tags=("ext2",), cmdline=("coal.iodelay=1000:2",)),
        guest("ext2_full", ["/usr/bin/ext2_full"], expect=r"ext2_full: \d+ checks, 0 failed", cost=5, budget=300, tags=("ext2",),
              image=_small_image),
        # disk commands of repeated passes over a tree and a file that fit in memory, counted by the kernel: none may be left.
        # No flush thread: whether the metadata is dirty or clean is the test's own doing (its sync)
        guest("cache_test", ["/usr/bin/cache_test"], expect=r"cache_test: \d+ checks, 0 failed", cost=6, budget=600,
              tags=("ext2",), cmdline=("coal.flush=0",)),
        # several processes that need the memory the caches hold, while others read: made for --smp 4
        guest("cache_pressure", ["/usr/bin/cache_test", "pressure"], expect=r"cache_test pressure: \d+ checks, 0 failed", cost=10,
              budget=600, tags=("ext2",), check=nobody_killed, deterministic=False),
        guest("kernel_test", ["/usr/bin/kernel_test"], expect=r"kernel_test: \d+ checks, 0 failed", cost=10, budget=600),
        guest("kernel_test_oom", ["/usr/bin/kernel_test", "oom"], expect=r"kernel_test: \d+ checks, 0 failed",
              cost=5, budget=600, check=oom_rounds,
              volatile=(r"\d+ KiB resident",)),    # how far a hog got before it was killed depends on I/O timing
        guest("sec_test", ["/usr/bin/sec_test"], expect=r"sec_test: \d+ checks, 0 failed", cost=10, budget=600),
        guest("memtest", ["/usr/bin/memtest"], expect=r"memtest: PASSED", count=None, cost=1),
        guest("sh_test", [SH, "/usr/bin/sh_test.sh"], expect=r"sh_test: \d+ checks, 0 failed", cost=3, budget=300),
        guest("applet_test", [SH, "/usr/bin/applet_test.sh"], expect=r"applet_test: \d+ checks, 0 failed", cost=2),
        Test("guest", "seed", guest=GuestSpec(argv=["/usr/bin/seed_test"]), deterministic=True, cost_s=0.5,
             tags=("guest", "seed"), needs=("qemu",), expect=r"random:[0-9a-f]{32}", seed_sensitive=True),
    ]


def virtio_tests():
    out = []
    for prof, fs, tag, mem in (("ide", "ext2", "ata", 128), ("ide", "fat", "fat", 128), ("microvm", "ext2", "microvm", 256)):
        for name, argv, expect in (("hello", ["/usr/bin/hello"], r"Hello, Coal OS!"),
                                   ("syscall_test", ["/usr/bin/syscall_test"], r"48 checks, 0 failed"),
                                   ("fs_stress", ["/usr/bin/fs_stress", "quick"], r"fs_stress: \d+ checks, 0 failed")):
            out.append(guest(name, argv, expect=expect, memory=mem, profile=prof, fs=fs, cost=3 if prof == "microvm" else 1.5,
                             tags=(tag,), count=None if name == "hello" else CHECKS))
    return out


def unit_tests():
    gw, mcp = "tools/coal-gateway/tests/", "tools/coal-mcp/tests/"
    no_qemu = {"COAL_TEST_NO_QEMU": "1"}
    tests = [
        host("unit", "gateway_frames", [gw + "test_frames.py"], 1, deterministic=True),
        host("unit", "gateway_http", [gw + "test_http.py"], 10),
        host("unit", "gateway_protocol_pty", [gw + "test_protocol.py", "HostProtocol"], 10, env=no_qemu, needs=("gcc",)),
        host("unit", "gateway_vmfork", [gw + "test_vmfork.py"], 2, deterministic=True),
        host("unit", "gateway_microvm", [gw + "test_microvm.py", "Microvm"], 2, deterministic=True),
        host("unit", "gateway_machine_choice", [gw + "test_machine_choice.py"], 3, deterministic=True),
        host("unit", "gateway_cpus", [gw + "test_cpus.py", "Cpus"], 2, deterministic=True),
        host("unit", "gateway_shared", [gw + "test_shared.py"], 4, deterministic=True),
        host("unit", "gateway_credit", [gw + "test_credit.py"], 2, deterministic=True),
        host("unit", "gateway_pipe_link", [gw + "test_pipe_link.py"], 2, deterministic=True),
        host("unit", "gateway_prebuilt", [gw + "test_prebuilt.py"], 2, deterministic=True),
        host("unit", "gateway_link_choice", [gw + "test_link.py", "LinkChoice"], 4, deterministic=True),
        host("unit", "gateway_tools_doc", [gw + "test_tools_doc.py"], 2, deterministic=True),
        host("unit", "gateway_replay_stall", [gw + "test_replay_stall.py"], 15, deterministic=True),
        host("unit", "gateway_restore_command", [gw + "test_restore_command.py", "RestoreCommand"], 7, deterministic=True),
        host("unit", "gateway_recorder", [gw + "test_recorder.py"], 1, deterministic=True),
        host("unit", "gateway_bundle", [gw + "test_bundle.py"], 1, deterministic=True),
        host("unit", "gateway_verdict", [gw + "test_verdict.py"], 2, deterministic=True, needs=("git",)),
        host("unit", "docs_check", ["tools/harness/docs_check.py"], 5, deterministic=True),
        host("unit", "gateway_session_quit", [gw + "test_session_quit.py"], 5, deterministic=True),
        host("unit", "gateway_context", [gw + "test_context.py"], 5, deterministic=True),
        host("unit", "gateway_context_write", [gw + "test_context_write.py"], 5, deterministic=True),
        host("unit", "gateway_security", [gw + "test_security.py"], 2, deterministic=True),
        host("unit", "agentd_fuzz", [mcp + "test_agentd_fuzz.py"], 5, needs=("gcc",)),
        host("unit", "agentd_fs", [mcp + "test_agentd_fs.py"], 3, needs=("gcc",)),
        host("unit", "agentd_hardening", [mcp + "test_agentd_hardening.py"], 3, needs=("gcc",)),
        host("unit", "gateway_transfer", [gw + "test_transfer.py"], 6, needs=("gcc",)),
        host("unit", "mcp_server", [mcp + "test_server.py"], 6, needs=("gcc",)),
        host("unit", "conformance_corpus", ["tools/harness/conformance/run.py", "--target", "host"], 5,
             count=re.compile(r"^total\s+(\d+)", re.M)),
        host("unit", "syscall_numbers", ["{sh}", SRC + "/scripts/check_syscall_numbers.sh"], 1, count=None),
        host("unit", "guest_result_line", ["tools/harness/result_line_test.py", "--build-dir", "{build}"], 10, qemu=True, deterministic=True,
             needs=("qemu", "e2fsprogs", "musl-gcc"), count=re.compile(r"^(ok) ", re.M)),
        host("unit", "guest_host_timeout", ["tools/sanitizers/test_guest_timeout.py"], 30, tags=("host-io",), qemu=True),
    ]
    for path in sorted(glob.glob(os.path.join(REPO, "tools/*/tests/test_*.py"))):
        rel = os.path.relpath(path, REPO)
        if any(rel in " ".join(t.cmd) for t in tests):
            continue
        tests.append(host("unit", os.path.basename(path)[5:-3], [rel], 2, deterministic=False))   # discovered
    return tests


def gateway_tests():
    gw = "tools/coal-gateway/tests/test_protocol.py"
    return [
        host("gateway", "protocol_qemu", [gw, "QemuProtocol"], 60, tags=("host-io",), needs=("qemu", "cmake")),
        host("gateway", "protocol_virtio", [gw, "QemuVirtioProtocol"], 60, tags=("host-io", "virtio"),
             needs=("qemu", "cmake")),
        host("gateway", "protocol_vsock", [gw, "QemuVsockProtocol"], 60, tags=("host-io", "virtio", "vsock"),
             needs=("qemu", "cmake", "vhost-device-vsock")),
        host("gateway", "microvm_program", ["tools/coal-gateway/tests/test_microvm.py", "SmallProgram"], 5, tags=("host-io", "microvm"),
             qemu=True, needs=("qemu-system-x86_64-microvm", "qemu-img", "gcc")),
    ] + [
        host("gateway", "link_fallback" + suffix, ["tools/coal-gateway/tests/test_link.py", "GuestLink"], 90, tags=("host-io", "virtio") + tags,
             needs=("qemu", "cmake"), env=env) for suffix, tags, env in ON_BOTH_MACHINES
    ]


def smoke_tests():
    return [host("smoke", "gateway_end_to_end", ["tools/coal-mcp/tests/smoke_test.py", "{build}"], 120,
                 tags=("host-io", "network"), qemu=True, count=re.compile(r"^(ok)", re.M)),
            # the command of the README quick start
            host("smoke", "quickstart", ["tools/coal-gateway/examples/quickstart.py", "--build-dir", "{build}"], 60,
                 tags=("host-io",), qemu=True, count=None),
            # docs/agent-vm/verdict.md's demo: exits 1 when an edited receipt passes or a step fails
            host("smoke", "verdict_demo", ["{sh}", "tools/coal-gateway/examples/verdict_demo.sh", "{build}"], 40, tags=("host-io",), qemu=True,
                 count=None, needs=("e2fsprogs", "strip", "git"))]


def net_regressions(text):
    """run.py reports Coal's failures and exits 0 either way; compare them with the baseline like the guest categories."""
    from .conformance import known_failures
    if not re.search(r"^net\s+\d+", text, re.M):
        return "no net row in the corpus report"
    m = re.search(r"net, coal fails: (.*)", text)
    failed = {"net/" + n.strip() for n in m.group(1).split(",")} if m else set()
    known = {k for k in known_failures() if k.startswith("net/")}
    if failed - known:
        return "regressions: %s" % ", ".join(sorted(failed - known))
    if known - failed:
        return "baseline is stale, these now pass: %s" % ", ".join(sorted(known - failed))
    return None


def net_loss_tests():
    """The guest's TCP and ARP survive lost SYNs and a lost ARP request: the connection comes up on a retransmission (1 s,
    then 2 s), the transfer completes, and nothing needs more than the RTO schedule allows. The link drops are counted, so the
    run proves the losses happened."""
    return [host("net", "syn_arp_loss", ["tools/bench/netbench.py", "{build}", "--loss", "0", "--runs", "1", "--size-mib", "1",
                                          "--drop-syn", "2", "--drop-arp", "1", "--max-s", "15"], 60,
                 tags=("host-io", "network"), qemu=True, count=re.compile(r"^(loss 0\.0% run)", re.M),
                 expect=r"\(dropped [3-9]\d* frames\)")]


# Every test of the gateway's own VMs names the machine: left to the gateway they would all run on microvm and none on pc, or, on a host whose
# QEMU has no microvm, all on pc. unit/kit checks that both are in the CI profile.
ON_BOTH_MACHINES = (("", (), {"COAL_MACHINE": "pc"}), ("_microvm", ("microvm",), {"COAL_MACHINE": "microvm"}))


def fork_tests():
    ok = re.compile(r"^(ok) ", re.M)
    tests = [host("fork", "machine_types", ["tools/harness/machine_test.py", "--build-dir", "{build}"], 30, tags=("fork", "microvm"), qemu=True,
                  deterministic=True, needs=("qemu-img", "gcc"), count=ok)]
    for suffix, tags, env in ON_BOTH_MACHINES:
        cmd = ["tools/harness/fork_test.py", "--build-dir", "{build}"]
        tests += [host("fork", "vm" + suffix, cmd, 20, tags=("fork",) + tags, env=env, qemu=True, deterministic=True, needs=("qemu-img", "gcc"), count=ok),
                  host("fork", "vm_2cpus" + suffix, cmd, 30, tags=("fork", "smp") + tags, env=dict(env, COAL_CPUS="2"), qemu=True,
                       needs=("qemu-img", "gcc"), count=ok),
                  host("fork", "free_pages" + suffix, cmd + ["--free-pages"], 40, tags=("fork",) + tags, env=env, qemu=True,
                       needs=("qemu-img", "gcc"), count=ok)]
        tests.append(host("fork", "mcp" + suffix, ["tools/harness/mcp_vmfork_test.py", "--build-dir", "{build}"], 20, tags=("fork",) + tags, env=env,
                          qemu=True, deterministic=True, needs=("qemu-img", "gcc"), count=ok))
    return tests + [
            host("fork", "bench", ["tools/harness/fork_test.py", "--build-dir", "{build}", "--bench"], 400,
                 tags=("host-io", "fork", "bench"), qemu=True, needs=("qemu-img", "gcc"), count=None)]


def replay_tests():
    return [host("replay", "run_bundles", ["tools/harness/replay_test.py", "--build-dir", "{build}"], 60, tags=("replay",),
                 qemu=True, deterministic=True, needs=("qemu",), count=re.compile(r"^(ok) ", re.M)),
            # cost: a recording plus 10 replays of about 97 s each (measured: 1000 to 1130 s a run); at 90 the host watchdog (10 x cost x load)
            # sat at the run time and a run on an idle host was cut as WATCHDOG
            host("replay", "sessions", ["tools/harness/session_test.py", "--build-dir", "{build}"], 220, tags=("replay",),
                 qemu=True, deterministic=True, needs=("qemu",), count=re.compile(r"^(ok) ", re.M)),
            # spawn, signal and wait in a recorded session
            host("replay", "session_jobs", ["tools/harness/session_test.py", "--build-dir", "{build}", "--jobs", "--replays", "2"], 90,
                 tags=("replay",), qemu=True, needs=("qemu",), count=re.compile(r"^(ok) ", re.M)),
            # a host directory mounted lazily in a recorded guest: only what is opened is fetched, replayable with no host
            host("replay", "context", ["tools/harness/context_test.py", "--build-dir", "{build}"], 300, tags=("replay",),
                 qemu=True, deterministic=True, needs=("qemu",), count=re.compile(r"^(ok) ", re.M)),
            # fork a recorded session after step 2: two children with different steps, each replayed alone five times
            host("replay", "branches", ["tools/harness/branch_test.py", "--build-dir", "{build}"], 300, tags=("replay",),
                 qemu=True, deterministic=True, needs=("qemu",), count=re.compile(r"^(ok) ", re.M)),
            # a session forked and its child replayed, through tools/call of the stdio server
            host("replay", "mcp_fork", ["tools/harness/mcp_fork_test.py", "--build-dir", "{build}"], 120, tags=("replay",),
                 qemu=True, needs=("qemu",), count=re.compile(r"^(ok) ", re.M)),
            # verdicts that repeat bit for bit, receipts checked and forged, planted causes found (no recording: every run is plain icount)
            host("replay", "verdict", ["tools/harness/verdict_test.py", "--build-dir", "{build}"], 200, tags=("replay",),
                 qemu=True, deterministic=True, needs=("qemu", "e2fsprogs", "strip"), count=re.compile(r"^(ok) ", re.M)),
            # the same sources built once more in another directory: the same kernel and disk, and a receipt from one build holds in the other
            host("replay", "verdict_elsewhere", ["tools/harness/verdict_elsewhere_test.py", "--build-dir", "{build}"], 120, tags=("replay",),
                 qemu=True, deterministic=True, needs=("qemu", "e2fsprogs", "strip", "git"), count=re.compile(r"^(ok) ", re.M)),
            # the archive that people download: works without a compiler, and its receipts are those of the build
            host("replay", "release", ["tools/harness/release_test.py", "--build-dir", "{build}"], 200, tags=("replay",),
                 qemu=True, needs=("qemu", "e2fsprogs", "strip", "git", "gcc"), count=re.compile(r"^(ok) ", re.M)),
            # the same recordings with three busy-loop processes on the host: they must replay all the same
            host("replay", "load_sessions", ["tools/harness/under_load.py", "--burners", "3", "--", "{py}", "tools/harness/session_load_test.py",
                                             "--build-dir", "{build}", "--count", "16"], 240, tags=("replay", "load"),
                 qemu=True, needs=("qemu",), count=re.compile(r"^(ok) session", re.M)),
            host("replay", "load_run_bundles", ["tools/harness/under_load.py", "--burners", "3", "--repeat", "2", "--", "{py}",
                                                 "tools/harness/replay_test.py", "--build-dir", "{build}"], 200, tags=("replay", "load"),
                 qemu=True, needs=("qemu",), count=re.compile(r"^(ok) under", re.M)),
            host("replay", "load_branches", ["tools/harness/under_load.py", "--burners", "3", "--", "{py}", "tools/harness/branch_test.py",
                                              "--build-dir", "{build}"], 400, tags=("replay", "load"),
                 qemu=True, needs=("qemu",), count=re.compile(r"^(ok) under", re.M))]


def conformance_tests():
    from . import conformance
    net = host("conformance", "net_vs_host", ["tools/harness/conformance/run.py", "--target", "both", "--category", "net",
                                               "--build-dir", "{build}"], 60, tags=("host-io", "network"), qemu=True,
               count=re.compile(r"^net\s+(\d+)", re.M), check=net_regressions)
    return conformance.tests() + [net]


def bench_tests():
    return [host("bench", "boottime", ["tools/harness/boottime.py", "--runs", "2", "--icount", "--build-dir", "{build}"],
                 20, tags=("bench", "host-io"), qemu=True, count=None),
            host("bench", "kbench", ["tools/bench/kbench.py", "--no-build", "--build-dir", "{build}", "--json", "{build}/kbench.json"],
                 70, tags=("bench", "host-io"), qemu=True, count=None),     # records numbers in guest time, asserts none
            guest("coalbench", ["/usr/bin/coalbench"], count=None, budget=600, cost=6, tags=("bench",),
                  expect=r"idle_irq", deterministic=False)]     # the last digits of every timing follow device timing


def debug_tests():
    k = "tools/sanitizers/kit.py"
    t = ("host-io", "debug")
    tests = [host("debug", "guests_panic_mode", [k, "guests"], 250, tags=t, qemu=True, count=None),
             host("debug", "sanitizer_selftest", [k, "selftest"], 150, tags=t, qemu=True, count=None)]
    tests[1].repeat_cap = 2         # 21 deliberate bugs, tens of minutes a run: `debug --repeat 30` is about guests_panic_mode
    tests.append(host("debug", "racecheck", [k, "race"], 300, tags=t, qemu=True, count=None))     # the preemption race checker (docs/testing/racecheck.md)
    tests[2].repeat_cap = 1         # a build of its own and twelve guests at a fixed seed: a second run is the same run
    return tests


def ext2_tests():
    img = "{build}/disk.pristine.img"
    t = ("ext2", "host-io")
    return [host("ext2", "fuzz_host", ["tools/ext2host/fuzz.py", "--ops", "500"], 120, tags=t, deterministic=True, needs=("gcc", "e2fsprogs"),
                 count=re.compile(r"ext2host fuzz: (\d+) checks, 0 failed")),
            host("ext2", "xattr_bounds", ["tools/ext2host/xattr_bounds.py"], 60, tags=t, deterministic=True, needs=("gcc", "e2fsprogs"),
                 count=re.compile(r"ext2 xattr_bounds: (\d+) checks, 0 failed")),
            host("ext2", "readahead_host", ["tools/ext2host/readahead.py"], 30, tags=t, deterministic=True, needs=("gcc", "e2fsprogs"),
                 count=re.compile(r"ext2 readahead: (\d+) checks, 0 failed")),
            host("ext2", "enospc_host", ["tools/ext2host/enospc.py"], 30, tags=t, deterministic=True, needs=("gcc", "e2fsprogs"),
                 count=re.compile(r"ext2 enospc: (\d+) checks, 0 failed")),
            host("ext2", "waits_host", ["tools/ext2host/waits.py", "--image", img], 30, tags=t, deterministic=True, needs=("gcc", "e2fsprogs"),
                 count=re.compile(r"ext2 waits: (\d+) checks, 0 failed")),
            host("ext2", "replace_host", ["tools/ext2crash/replace.py", "--image", img, "--seeds", "4",
                                          "--kinds", "plain,cross,link,dir,crossdir"], 90, tags=t,
                 deterministic=True, needs=("gcc", "e2fsprogs"), count=re.compile(r"replace: (\d+) cuts, 0 problems")),
            host("ext2", "replace_nomem", ["tools/ext2crash/replace.py", "--image", img, "--seeds", "6", "--nomem", "4",
                                           "--kinds", "cross,link,dir,crossdir"], 90, tags=t,
                 deterministic=True, needs=("gcc", "e2fsprogs"), count=re.compile(r"replace: (\d+) cuts, 0 problems")),
            host("ext2", "crash_host", ["tools/ext2crash/crash.py", "--image", img, "--seeds", "3", "--cuts", "24"], 60, tags=t,
                 deterministic=True, needs=("gcc", "e2fsprogs"), count=re.compile(r"crash: (\d+) cuts, 0 problems")),
            host("ext2", "crash_host_midsync", ["tools/ext2crash/crash.py", "--image", img, "--seeds", "4", "--cuts", "24", "--midsync", "6"],
                 60, tags=t, deterministic=True, needs=("gcc", "e2fsprogs"), count=re.compile(r"crash: (\d+) cuts, 0 problems")),
            host("ext2", "crash_qemu", ["tools/ext2crash/crash.py", "--image", img, "--qemu", "--build", "{build}", "--seeds", "4",
                                        "--cuts", "24", "--guest-verify", "4"], 240, tags=t + ("crash",), qemu=True,
                 deterministic=True, needs=("e2fsprogs", "gcc"), count=re.compile(r"crash: (\d+) cuts, 0 problems")),
            host("ext2", "crash_qemu_midsync", ["tools/ext2crash/crash.py", "--image", img, "--qemu", "--build", "{build}", "--seeds", "2",
                                                "--cuts", "24", "--guest-verify", "4", "--midsync", "6"], 150, tags=t + ("crash",),
                 qemu=True, deterministic=True, needs=("e2fsprogs", "gcc"), count=re.compile(r"crash: (\d+) cuts, 0 problems")),
            host("ext2", "crash_qemu_flusher", ["tools/ext2crash/crash.py", "--image", img, "--qemu", "--build", "{build}", "--seeds", "4",
                                                "--cuts", "24", "--guest-verify", "4", "--flush", "1000"], 240,
                 tags=t + ("crash",), qemu=True, deterministic=False, needs=("e2fsprogs", "gcc"),
                 count=re.compile(r"crash: (\d+) cuts, 0 problems")),
            host("ext2", "xcheck", ["tools/ext2host/xcheck.py", "--build", "{build}"], 240, tags=t, qemu=True, deterministic=True,
                 needs=("e2fsprogs", "gcc"), count=re.compile(r"xcheck: (\d+) checks, 0 failed"))]


def fuzz_tests():
    k = "tools/sanitizers/kit.py"
    return [host("fuzz", "seeded_5min", [k, "fuzz", "300"], 400, tags=("host-io", "fuzz"), qemu=True, count=None),
            host("fuzz", "nightly", [k, "nightly", "60"], 3700, tags=("host-io", "fuzz", "nightly"), count=None)]


def all_suites():
    s = [Suite("unit", "host-only tests: codecs, HTTP, agentd on a pty, the conformance corpus on this host",
               ("unit", "host"), ("tools/coal-gateway", "tools/coal-mcp", "tools/harness", "tools/testkit"), unit_tests()),
         Suite("guest", "user-space test programs run by init under QEMU, deterministic (icount, fixed seed)",
               ("guest", "deterministic"), (SRC + "/kernel", SRC + "/userspace", SRC + "/include", SRC + "/boot",
                                            SRC + "/CMakeLists.txt"), guest_tests()),
         Suite("ata", "the same programs on an ext2 root behind the ATA controller", ("guest", "ata", "deterministic"),
               (SRC + "/kernel/drivers/storage", SRC + "/kernel/fs/ext2"),
               [t for t in virtio_tests() if t.guest.profile == "ide" and t.guest.fs == "ext2"]),
         Suite("fat", "the same programs on a FAT16 root (rootfstype=fat): the FAT driver's smoke suite", ("guest", "fat", "deterministic"),
               (SRC + "/kernel/fs/fat", SRC + "/kernel/fs/vfs"), [t for t in virtio_tests() if t.guest.fs == "fat"]),
         Suite("microvm", "the same programs on QEMU's microvm machine with virtio-mmio",
               ("guest", "microvm", "deterministic"), (SRC + "/kernel/drivers/virtio", SRC + "/kernel/drivers/timer"),
               [t for t in virtio_tests() if t.guest.profile == "microvm"]),
         Suite("ext2", "ext2 driver in a user-space harness (differential fuzz, power-cut replay) and under QEMU's write log",
               ("ext2", "host-io"), (SRC + "/kernel/fs", "tools/ext2host", "tools/ext2crash", SRC + "/scripts/mkext2.py"), ext2_tests()),
         Suite("gateway", "the agent protocol and agentd against the real kernel (host-driven)", ("host-io", "gateway"),
               ("tools/coal-gateway", SRC + "/userspace/agentd", "docs/agent-vm"), gateway_tests()),
         Suite("smoke", "coal-mcp end to end: build, boot, commands, files, jobs, snapshots, network (host-driven)",
               ("host-io", "network", "smoke"), ("tools/coal-mcp", "tools/coal-gateway", SRC + "/userspace/agentd"),
               smoke_tests()),
         Suite("fork", "whole-VM snapshot, restore and fork: state, divergence, random numbers, clocks, commit and abort (host-driven)",
               ("fork",), ("tools/coal-gateway", "tools/harness/fork_test.py", "tools/harness/mcp_vmfork_test.py", "tools/harness/machine_test.py", SRC + "/kernel/core", SRC + "/kernel/drivers/timer"),
               fork_tests()),
         Suite("replay", "replay bundles: a command, or a session of steps over the agent link, recorded in a fresh guest replays with identical bytes and instruction count",
               ("replay",), ("tools/coal-gateway/coal_gateway/recorder.py", "tools/harness/replay_test.py", "tools/harness/session_test.py",
                "tools/harness/branch_test.py", "tools/harness/under_load.py", "tools/harness/session_load_test.py", "tools/harness/mcp_fork_test.py",
                "tools/coal-gateway/coal_gateway/transport.py", "tools/harness/context_test.py", "tools/coal-gateway/coal_gateway/context.py",
                "tools/coal", "tools/coal-gateway/coal_gateway/verdict.py", "tools/coal-gateway/coal_gateway/cause.py", "tools/coal-gateway/coal_gateway/trees.py",
                "tools/harness/verdict_test.py", "tools/harness/verdict_elsewhere_test.py", SRC + "/kernel/drivers/timer", SRC + "/userspace/agentd"),
               replay_tests()),
         Suite("conformance", "shell-level corpus: every category in a guest, compared with the Linux expectations; network cases host-driven",
               ("conformance",), ("tools/harness", SRC + "/userspace/coalbox", SRC + "/userspace/sh", "tools/testkit/baselines"),
               conformance_tests()),
         Suite("difftest", "syscall differential corpus and file-operation fuzzer against Linux; LTP (long)", ("difftest",),
               ("tools/difftest", SRC + "/kernel", SRC + "/include", SRC + "/userspace/libc", "tools/testkit/baselines"),
               difftest_suites.tests()),
         Suite("threads", "pthreads, futex, epoll and friends: static musl and glibc programs in a guest", ("threads", "deterministic"),
               ("tools/testkit/guest", SRC + "/kernel", SRC + "/include"), threads_suites.tests()),
         Suite("dynamic", "dynamically linked musl and glibc programs: interpreter, relocations, TLS, dlopen, fork+exec through the loader",
               ("dynamic", "deterministic"), ("tools/testkit/guest", "tools/testkit/testkit/dynamic_suites.py", SRC + "/kernel", SRC + "/include"),
               dynamic_suites.tests()),
         Suite("net", "TCP and ARP under injected loss: lost SYNs and a lost ARP request (host-driven, through a frame filter)",
               ("net", "host-io", "network"), ("tools/bench/netbench.py", SRC + "/kernel/net", SRC + "/include"), net_loss_tests()),
         Suite("python", "CPython 3.12 (pinned python-build-standalone, musl) in a guest: threads, subprocess, json, os, sockets, unittest, pytest",
               ("python", "deterministic"), ("tools/testkit/guest", "tools/testkit/testkit/python_suite.py", SRC + "/kernel", SRC + "/include"),
               python_suite.tests()),
         Suite("distro", "real Ubuntu binaries (bash, coreutils, ...) with their shared libraries in a guest; each workload's output must equal the host's",
               ("distro", "deterministic"), ("tools/testkit/guest/distro", "tools/testkit/testkit/distro_suite.py", "tools/harness/distro_context_test.py", "tools/coal-gateway/coal_gateway/context.py", SRC + "/kernel", SRC + "/include"),
               distro_suite.tests()),
         Suite("debug", "debug kernel (UBSan, heap hardening, lock checker; panic mode): every guest program and the sanitizer selftest",
               ("debug", "host-io"), (SRC + "/kernel", SRC + "/include", SRC + "/CMakeLists.txt", "tools/sanitizers"),
               debug_tests()),
         Suite("fuzz", "coverage-guided system call fuzzer on the debug kernel: a fixed-seed 5 minute run from the committed corpus; "
               "`fuzz/nightly` is a 60 minute campaign (run it by name)", ("fuzz", "host-io"),
               ("tools/fuzz", SRC + "/kernel/cpu", SRC + "/userspace/tests/fuzz_executor.c"), fuzz_tests()),
         Suite("bench", "boot time and micro-benchmarks", ("bench",), ("tools/bench", "tools/harness/boottime.py"),
               bench_tests())]
    for suite in s:
        for t in suite.tests:
            t.suite = suite.name
    return s


def orphans():
    """User-space test programs in CMakeLists.txt that no test runs, and the opposite."""
    with open(os.path.join(REPO, SRC, "CMakeLists.txt")) as f:
        programs = set(re.findall(r"add_user_program\((\w+)", f.read())) | {"abi_test"}
    used = set()
    for suite in all_suites():
        for t in suite.tests:
            if t.guest and suite.name != "distro":      # distro runs the host's programs, not ours
                used |= {os.path.basename(a)[:-3] if a.endswith(".sh") else os.path.basename(a)
                         for a in t.guest.argv if a.startswith("/usr/bin/")}
    scripts = {"sh_test", "applet_test"}
    return sorted(p for p in programs - used - set(NOT_TESTS) if p not in scripts), sorted(used - programs - scripts - {"sh"})
