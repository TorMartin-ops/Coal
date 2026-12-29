# Testing Coal OS

One entry point runs every test:

```sh
tools/testkit/coaltest --all                 # everything runnable on this host
tools/testkit/coaltest guest                 # one suite (name), or suite/test, or a test name glob
tools/testkit/coaltest --changed             # the suites worth running for the paths you touched
tools/testkit/coaltest --all --repeat 3      # each test three times, identical verdicts and output required
tools/testkit/coaltest --list                # suites, tests, tags, devices, cost estimate
python3 -m testkit ...                       # the same, from tools/testkit
```

Python 3 standard library, QEMU, CMake, NASM, mtools and a C compiler are all it needs. `tools/testkit/coal_test.sh` keeps
the old "build and boot once" entry point (it runs `coaltest hello`).

## Philosophy

1. **Deterministic by default.** Guest tests do not poll a host clock. QEMU runs under
   `-icount shift=6,sleep=off,align=off`: the guest's clock is the number of instructions it has executed, and idle time
   is skipped, so a `sleep 3` costs nothing and a loaded host changes how long a run takes, never what it does. The
   RTC is fixed (`-rtc base=2026-01-01T00:00:00,clock=vm`), the network is absent, and the kernel random generator is
   seeded from the kernel command line (`coal.seed=N`). Time limits are guest-time budgets enforced inside the guest
   (`coal.budget=`); the host's wall-clock watchdog exists only to catch a guest that has stopped completely, and it
   is stretched by the measured host load.
2. **No host input during a run.** `init` has a test mode (`coal.test=PROG,ARG,...`): it runs one program with its
   output on COM1, prints `@@COALTEST exit=... ns=... key=...` and powers off. The program writes to the same port, so only a line
   with the random key of the run counts; the program cannot read the key (`unit/guest_result_line`). init's own report through the kernel (port 0xE9) counts before that line. Nothing the host does while the guest runs can
   change what the guest sees. Disk writes go to a private snapshot overlay.
3. **Isolated.** Each QEMU has its own temp directory (overlay, serial log, pidfile) and its own process group. It is
   stopped only through its own pid. Nothing in the kit finds processes by name; `pkill qemu` is never the answer.
4. **Admitted.** Every QEMU start, from `coaltest` or from the gateway, first takes a slot of the user's
   semaphore (below). Several agents or sessions on one small host queue instead of overloading it.
5. **No retries, ever.** A test runs once per requested repetition. A failure is a failure. `--repeat N` runs each test
   N times with the same seed and demands identical verdicts and, for deterministic tests, identical normalised serial
   output (kernel time stamps and the guest clock removed). Any divergence is reported as `NONDETERMINISM` with a diff.
   `--seeds K` runs K different seeds; each must pass and output may differ between seeds only where the test says so.
6. **Every failure is replayable.** When a guest test fails, `coaltest` re-runs it under QEMU record/replay and writes a
   repro bundle (below), then verifies that the replay reproduces the recorded serial output byte for byte.

## Suites

`tools/testkit/coaltest --list` is authoritative; the registry is `tools/testkit/testkit/suites.py`.

| Suite | What | Deterministic |
| --- | --- | --- |
| `unit` | host-only: gateway codec, HTTP, agentd on a pty, MCP server, fuzzing, conformance corpus on this host, syscall numbers, the kit's own tests | verdict (frames: output too) |
| `ata` | `hello`, `syscall_test`, `fs_stress` on an ext2 root behind the ATA controller | verdict and output |
| `fat` | the same on a FAT16 root (`rootfstype=fat`): the FAT driver's smoke suite | verdict and output |
| `ext2` | `fuzz_host`: the ext2 driver in a user-space harness against the host file system on mke2fs images (1/2/4 KiB blocks, 128/256 byte inodes), then `e2fsck -fn`. `readahead_host`: the inode table is read several blocks at a time, and an unreadable block fails only its own inodes. `enospc_host`: a write refused for lack of space leaves nothing readable behind (free blocks carry a mark). `waits_host`: how often making and replacing files waits for the disk, counted. `replace_host`: a file or an empty directory replaced by a rename (from the same or another directory, with or without a second hard link) shows one whole version after a power cut anywhere. `replace_nomem`: the same while allocations fail. `crash_host`, `crash_host_midsync`, `crash_qemu`, `crash_qemu_midsync`, `crash_qemu_flusher`: power-cut suite, see below. `xcheck`: files written by Coal read by `debugfs`, and `mke2fs` images (1/2/4 KiB, 128/256 byte inodes, default features) read by Coal. Guest `ext2_full`: block and inode exhaustion (ENOSPC) on an 8 MiB image | `fuzz_host`, `crash_host`, `crash_host_midsync`: verdict and output; `crash_qemu`, `crash_qemu_midsync`: verdict |
| `guest` | user-space programs run by init: `abi_test syscall_test libc_test fault_test fs_stress kernel_test` (and `oom`), `sec_test` (one case per security finding; `sec_test NAME` runs one), `memtest`, `sh_test.sh`, `applet_test.sh`, `hello`, `seed` | verdict and output |
| `virtio` | `hello`, `syscall_test`, `fs_stress` on a virtio-blk root | verdict and output |
| `microvm` | the same on `-M microvm` with virtio-mmio | verdict and output |
| `gateway` | agent protocol and agentd against the real kernel over COM2, virtio console, vsock | verdict only |
| `smoke` | coal-mcp end to end (build, boot, commands, files, jobs, snapshots, network) | verdict only |
| `conformance` | the shell corpus, one guest per category (`files pipes processes signals text agent`; `agent` holds the commands and options agents emit, see `tools/harness/conformance/gnu_vs_coalbox.py` for the same cases run against GNU and coalbox on the host) against `tools/testkit/baselines/conformance_known_failures.txt`: a case outside the list that fails is a regression, a listed case that passes makes the list stale. The `net` category talks to servers on the host and stays host-driven | categories: verdict and output; `net`: verdict only |
| `difftest` | `corpus` and `fuzz`: the syscall differential programs of `tools/difftest` run in one guest each and compared with the Linux host; known divergences in `baselines/difftest_*.txt`. `ltp`: the LTP syscalls subset through the gateway, tagged `long` (about an hour; not in `--all` or `--ci`, run it by name or `--tag long`) against `baselines/ltp_known_failures.txt` | corpus, fuzz: verdict and output; `ltp`: verdict only |
| `debug` | the debug kernel (`build/debug`, `COAL_PROFILE=test`): every guest program with UBSan, heap and lock checks in panic mode, and the sanitizer selftest (see `sanitizers.md`). `racecheck`: the preemption race checker's kernel (`build/race`) on a selection of thread tests at a fixed seed; a report that `tools/sanitizers/racecheck_known.txt` does not list fails it, and so does a FAIL of a test that checks a race's effect (see `racecheck.md`). Not in `--ci` | verdict only |
| `fuzz` | `seeded_5min`: fixed-seed 5 minute fuzz run from `tools/fuzz/corpus`, fails on a finding that is not in `tools/fuzz/known_crashes.txt`. `nightly`: 60 minute campaign, runs only when named (`coaltest fuzz/nightly`). See `fuzzing.md`. Not in `--ci` | verdict only |
| `bench` | boot timeline, `coalbench` | verdict only |
| `fork` | whole-VM snapshot, restore and fork: state, divergence, random numbers, clocks, commit and abort ([fork.md](../agent-vm/fork.md)); `free_pages`: freed memory goes back to the host, and a copy that gives memory back changes nothing for the others; each of them on the `pc` machine and, as `NAME_microvm`, on `microvm`. `machine_types`: which machine the gateway chooses, a screen on request, snapshots that come back on their own machine. `bench` measures it | `vm`: verdict and output; `bench`: verdict only |
| `replay` | recordings: single commands, multi-step sessions, jobs, branches, a session with a context mount, and the same recordings with three busy-loop processes on the host (`load_*`) ([replay.md](../agent-vm/replay.md)) | verdict and output (`session_jobs`, `context`, `load_*`: verdict) |
| `threads` | pthreads, futex, epoll and friends: static musl and glibc programs in a guest, also with `--smp N` | verdict and output |
| `dynamic` | dynamically linked musl and glibc programs: interpreter, relocations, TLS, dlopen, fork+exec through the loader | verdict and output |
| `python` | CPython 3.12 (python-build-standalone, musl) in a guest: threads, subprocess, json, os, sockets, unittest, pytest | verdict and output |
| `distro` | real Ubuntu 24.04 binaries with their shared libraries in a guest, output equal to the host's: bash, coreutils, git, gcc and make, python3, node 22, cargo, and a context mount (`distro/context`); host names through glibc (`distro/dns`), `su`, `runuser`, `setpriv` and `capsh` (`distro/privs`) and a PostgreSQL server (`distro/postgres`), whose output must equal what Linux gave (`w_*.expected`) ([workloads](../compat/workloads.md)) | verdict only |

"Verdict only" suites are driven from the host over a socket (COM2 or the network). Which guest instruction a
host byte arrives at depends on host timing, so output cannot be bit-identical and the suites are tagged `host-io`
(and `network` where they talk to servers on the host). They still run under admission control, with timeouts scaled by
host load (`COAL_TIMEOUT_SCALE`), and `--repeat` still demands the same verdict every time. Everything a guest can check
by itself is in the deterministic suites; the host-driven ones test the host side of the link.

Baselines work like the conformance one: a new divergence or failure fails the run, and an entry that no longer happens
makes the list stale and fails it too. After a deliberate change run the test with `COAL_TESTKIT_UPDATE_BASELINES=1` to rewrite it.

## Admission control

`/tmp/coal-testkit-UID/0 .. N-1`, N = `max(1, nproc - 1)` (override: `COAL_TESTKIT_SLOTS`). A guest holds an
exclusive `flock` on a free slot file for the whole life of its QEMU: a non-blocking try over all slots, then a blocking
wait on slot 0. From a shell, `flock /tmp/coal-testkit-$(id -u)/0 CMD` takes part. `coaltest --slots` shows which are busy.
The directory belongs to one user (mode 0700, made by the first run; one that somebody else can write to is refused), so two users of a host do not
queue for each other. `COAL_TESTKIT_SLOT_DIR` names another directory; a slot file that is a symbolic link is refused there too.
A process tree holds one slot: `coaltest` sets `COAL_TESTKIT_SLOT_HELD` for host tests that start QEMU themselves, and the
gateway's `Machine` (and the test fixtures in `tools/coal-gateway/tests/support.py`) take a slot only when it is not
set. `tools/testkit/testkit/slots.py` has no dependencies so other tools can import it.

## Repro bundles

A failing guest test leaves `build/testkit-results/repro/<suite>-<test>-seed<N>/`:

| File | Content |
| --- | --- |
| `manifest.json` | test, seed, verdict, kernel and disk SHA-256, kernel command line, QEMU version, whether the failure reproduced under record, whether the replay was identical |
| `kernel.bin`, `disk.img` | exactly what ran (sparse copies) |
| `rr.bin` | the QEMU record/replay log |
| `output_run*.log`, `record/serial.log`, `replay/serial.log` | serial output of the failing run, the recording, the replay |
| `gateway_runlog/` | the gateway's per-run JSONL log, for host-driven tests |
| `replay.sh` | `sh replay.sh` replays and checks the output; `sh replay.sh gdb` starts QEMU with `-icount rr=replay -s -S` and attaches gdb to `kernel.bin` |

Breakpoints, `finish` and `reverse-stepi` were checked in a replay under gdb. `coaltest --replay DIR [--gdb]` does the
same as `replay.sh`. Host-driven tests get the logs but no recording (QEMU is driven by the host there). The record run
uses `sleep=on` because QEMU's record/replay hangs with `sleep=off`; the virtual time of the recording differs from the
failing run only in how idle time is spent, which is what a replay of a recording needs.

Root disk of a recording: QEMU 8.2's `blkreplay` hangs a recording at the first guest disk read (QEMU uses no CPU time, the
vCPU and the main loop both wait; it happens with virtio-blk and ATA, with or without `sleep=off`, `aio=threads` and
`ioeventfd=off`), and without `blkreplay` a replay of a longer run diverges. So record and replay boot with the root disk
in guest RAM: the image is passed with `-initrd`, the kernel reads it from the PVH module list and serves it as device
`ram` (`root=ram`, `kernel/drivers/storage/ramdisk.c`), and QEMU has no block device at all. Guest memory is larger by the
image size. The failing run itself still uses virtio-blk; the recording reproduces the guest's behaviour, not the host
I/O timing. A recording of `hello` and one of `ext2_test` replay with identical serial output.

A watchdog ends any QEMU that has used no CPU time and written no serial output for 120 s (scaled by host load): the verdict
is WATCHDOG, the slot is released, `record/qemu.stacks` holds the host stacks, and for a recording the manifest says
`record_failed` and the replay is skipped.

Idle time and block I/O: with `sleep=off` an idle CPU that waits for the disk would let virtual time jump to the next far
timer. In test mode (`coal.test=`) the kernel keeps a 200 us clock event armed while a virtio-blk request is in flight, so
an idle step is short. `guest/ext2_test` costs 166 M instructions instead of 425 M, and the boot clock no longer jumps.

What that leaves host dependent, and the switch that removes it: a virtio-blk request is finished by the host in host
time, so how many instructions the other tasks run (or how many 200 us steps the idle clock makes) before the completion
interrupt differs from run to run. The verdict normally does not depend on it; the guest clock, every time stamp and any
ordering between a task and the flusher do (`guest/ext2_test` failed two checks in 11 of 12 runs for that reason until the
kernel was fixed, with different numbers each time). With `coal.iodelay=US[:SEED]` on the kernel command line
(`coaltest --io-delay US[:SEED]`, or `$COAL_IO_DELAY`, adds it to every guest) the driver stops the clock event device,
hands the request to the device and halts: nothing runs and no timer moves the clock until the completion interrupt, so the
request costs no guest time whatever the host needed. Then the caller sleeps until US microseconds after it issued the
request (with SEED: 0..2*US, drawn per request from a generator started with SEED) and the other tasks run in that window.
A run then repeats bit for bit, time stamps and `ns=` included, on a busy host as on an idle one, and each value is one
interleaving of disk waits that can be swept (`--io-delay 200`, `--io-delay 100:3`, ...). Needs one CPU and the local
APIC timer; the kernel also stops the CMOS clock and PIT channel 0, whose emulated timers would move a halted CPU's clock.
It is off by default: without it the disk waits overlap with other tasks the way they do on real hardware.

## Outputs

`coaltest` prints a table (result, runs, cases or checks counted, guest milliseconds, guest Mi-instructions, host
seconds). `--json FILE` and `--junit FILE` write the same data; `--ci` writes both to `build/testkit-results/`. Guest
instructions are the guest time divided by the clock's nanoseconds per instruction (64): an upper bound that includes
idle time the clock skipped.

## Fast loops

`--changed [BASE]` maps the files you touched (working tree, plus commits since the merge base with BASE, default `main`)
to suites through each suite's `paths`. Examples: a change under `kernel/drivers/virtio` runs `virtio`, `microvm`,
`guest`-tagged tests of that area; a change under `tools/coal-gateway` runs `unit`, `gateway`, `smoke`.

## CI

`.github/workflows/coal.yml` (copy in `docs/testing/coal.yml.example`) builds and runs `coaltest --ci`
(the hermetic suites, `--repeat 2`) on `ubuntu-latest` with TCG, and, when the repository variable `COAL_KVM_RUNNER`
names a runner with `/dev/kvm`, runs `--ci --accel kvm`. The workflow file has to be added to the repository by hand.

## Writing a test

* A guest program: add it to `src/CoalOS/CMakeLists.txt` (`add_user_program`, and the disk image `mcopy` list) and a
  `guest(...)` line to `suites.py`. Print `NAME: N checks, M failed` (see `userspace/tests/check.h`) and exit non-zero
  on failure. `coaltest --lint` fails if a built test program is not registered.
* Do not read the wall clock to decide anything that matters, do not sleep to "let something settle": wait for the event
  (a pipe, a wait status), or for guest time with an explicit budget.
* If a test is flaky, that is a bug in the test or the kernel. Under icount a race becomes a deterministic failure you
  can replay and bisect; fix the race.

## ext2 consistency testing

The default machine is ext2 on virtio-blk. Every guest run gets a private copy of the disk image; after the guest powers
off, `e2fsck -fn` must find the image clean and marked clean, and the free block and inode counts must agree three ways:
the superblock's totals (what `statfs` and `df` show; e2fsck lets a wrong total pass), the group descriptors and a recount
of the bitmaps (`ext2img.counts`). `fs_stress_ext2` and `ext2_test` exercise the driver in a
guest; `cache_test` counts the disk commands of repeated passes over a tree and a file that fit in memory (none may be left)
and checks that a process that needs the memory gets it; `cache_pressure` (run it with `--smp 4` too) has four processes
need the memory that the caches hold while two others read files, and nobody may be killed; `ext2_test_evict` and `fs_stress_evict` run the same programs with a dentry cache of 16 names (`coal.dcache=16`),
so that inodes leave memory right after the last close while their pages stay cached, and `ext2/xcheck` writes its tree
once more that way with the flusher off: the one sync at power-off must write pages whose inodes are gone.
`ext2_test_iodelay` runs `ext2_test` with `coal.iodelay=1000:2` (see "Idle time and block I/O"): one fixed interleaving of
the program, its syncing child and the flusher, chosen because a kernel that lets write-back delay a deletion fails
three checks there, every time. A setting names one interleaving of one build: a change to the kernel or to `ext2_test`
moves it, so whoever changes either checks again that the setting still fails without the fix (`.put_deleted = NULL`);
`test_delete_frees_at_once` itself does not depend on one setting (without the fix it failed at 9 of 11 settings swept).
`ext2_test` also checks the other holders of a deleted file: a descriptor a forked child closes last, shared and private
mappings unmapped after the unlink, and a program running from the file, whose space must be free when it has exited.
`difftest/fuzz_ext2` runs the difftest fuzzer with its work directory on ext2 (baseline
`baselines/difftest_fuzz_ext2_known.txt`, generated by `COAL_TESTKIT_UPDATE_BASELINES=1`).

`ext2/crash_*` (tools/ext2crash) cut the power in the middle of a seeded create/write/rename/unlink/truncate workload
(`ext2_crash` in the guest, or the same source in `tools/ext2host`). The disk is wrapped in QEMU's `blklogwrites`, which
records every write and flush. For seeded points of the log, in two modes (a prefix of the writes, and a random subset
of the writes since the last flush, which is what a drive with a volatile cache may leave), the disk is rebuilt and:

1. `e2fsck -fn` may report only leaked blocks/inodes, wrong counters, unattached inodes and entries whose inode was not
   written yet; anything else fails the cut;
2. `e2fsck -fy` must repair it, and a second `-fn` must be clean;
3. every file that an `fsync` had made durable (the workload writes a marker block after each round) must read back with
   the right contents, from the host harness and, for a sample of cuts, from Coal booted on the repaired image
   (`ext2_verify`). Files not yet fsynced may be absent, end early or contain holes, never other data;
4. no file shows a block it did not write. Before the workload runs, free blocks of the image are filled with a mark
   (`--poison N` per group; the run fails if the workload writes a free block without one), and the mark must not be
   readable in any file of the repaired image, `/lost+found` included. On a fresh image a block that was handed to a
   file before its data reached the disk would read as zeros and pass for a hole; on a used disk it is somebody's
   deleted file.

What a file that was being written looks like after a cut. `sync`, `fsync` and the flush thread are the same code
(`ext2_sync_fs`): with writers held off, all dirty file data, a disk flush, then the metadata in dependency rounds with
a flush between them: the block bitmap, the indirect block ("the bit before the pointer"), the inode ("the pointer
before the size and block count"), the names. Without a journal the indirect block and the inode cannot change together,
so a cut between the two leaves a block map that is ahead of the size. Every block it lists was written with the file's
data by the same sync, before the flush that precedes the metadata. `e2fsck` reports `i_size is N, should be M` and sets
the size to the end of the last mapped block, so the repaired file can be up to one block longer than what was written,
with zeros behind the real end (the page was zeroed before it was written). The manifest's `g:` state allows exactly
that: a size up to the written length, or the written length rounded up to the block size, every byte the generated
one or zero. `tools/ext2crash/trace.py IMG LOG --around CUT` prints the writes around a cut with the structure each
block is.

`crash_host_midsync` and `crash_qemu_midsync` make that case repeatable: `--midsync N` lets the workload call `sync`
after about one `write` in N (a random stream of its own, the same operations), which is what the flush thread does to
a file somebody is writing, without depending on the guest clock.

`python3 tools/ext2crash/crash.py --image build/testkit/disk.pristine.img --seeds 8 --cuts 30 [--qemu --build build/testkit --guest-verify 4] [--keep DIR]`
runs it by hand; `--keep` saves the log, the events and the image of every failing cut.
`crash_qemu` runs with the flusher thread off (`coal.flush=0`) and a large guest budget: QEMU's `-icount sleep=off` warps virtual
time to the next timer while the guest waits for host disk I/O, so under host load the budget is consumed by I/O latency (this was
the seed-7 stall; it is not a deadlock, `coal.ext2wd=SECONDS` starts a watchdog that dumps lock owners and task wait states).
The verdict and the printed output are identical between runs. The logged data bytes are not bit-identical, because guest
timestamps in the inodes come from a clock that jumps with that warp (`coal.iodelay`, above, removes that for a run that wants it).
Kit-wide fixes on the QEMU side were investigated, none is clean. With `sleep=off`, QEMU advances virtual time to the next timer when every
vCPU is halted, and a virtio completion is delivered by the host main loop in real time, so the guest time at which an I/O
completes depends on host I/O latency. `blkreplay` in run mode is a pass-through and cannot order completions; record/replay
makes it exact but needs `sleep=on`, which ties virtual time to wall time. Spinning in the guest while requests are in flight
removes the large jumps but makes the executed instruction count, and so every timestamp, depend on host speed. Counting the
budget in instructions is not possible from the guest. What is guaranteed: the verdict and printed output of a test do not depend on
the warp (repeat runs compare them), guest budgets are far above the work (the warp only moves time forward by timer
intervals), and the host watchdog scales with host load. Do not compare file times or raw disk bytes between runs.

`crash_qemu_flusher` keeps the 1 s flusher on as a stress
variant; its verdict must hold, its output is not compared.

## Known unexplained failures

- 2026-11-30, commit ef8f123 (`--ci --repeat 3`): `distro/coreutils` gave PASS, FAIL, PASS for the same seed. In the
  failing run `awk` died at start-up (`pf: PID 23: segmentation fault at 0x28 (rip 0x5562b159303d)`), which left
  `tree/beta/f1.txt` empty. One occurrence. About 170 further runs (the same commit and main 0fa08af: repeats, 84 seeds, a
  CPU hog beside QEMU, 300 rounds of `distro/loop`) did not reproduce it. Failure bundles of a run like this are now kept
  under `~/coal-bundles` (below), with both runs' serial logs and the differing output.

## Failure bundles

Every FAIL, NONDETERMINISM, PANIC, TIMEOUT or WATCHDOG result writes a bundle under `--out/repro/`. It is also copied to
`$COAL_BUNDLE_DIR` (default `~/coal-bundles`, `off` disables) as `<date>-<test>-seed<N>`; the newest 40 are kept. The bundle
holds each run's serial log (`output_run*.log`) and, for NONDETERMINISM, `diff.txt` with the differing guest output.
