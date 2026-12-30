# Coal OS

Coal OS is a small x86_64 kernel that speaks the Linux system call ABI, and a set of host tools that
let an agent drive it. The goal is an execution VM for agents that have to run code and check the
result: boot a machine in about a second, run commands in it, copy it, record what happened
and replay it exactly, and give it files from the host without giving it the host.

Unmodified Linux binaries run on it: static musl and glibc programs, and dynamically linked Ubuntu 24.04
programs such as bash, git, gcc, make, python3, node 22 and cargo. It runs on QEMU, with KVM or without it (TCG);
the test gate runs on TCG.
It started as a student project (IKT218, University of Agder, 2025) and is now maintained by one person.
It is not a security boundary: see [SECURITY.md](SECURITY.md).

## Why Coal

- What it is for: a test verdict that somebody else can compute again, without KVM. A command runs on a source tree in a fresh guest; the receipt is a JSON file of 1.1 to 1.8 KB in our runs. Whoever has the same sources and the same build of Coal gets the same output and the same instruction count, or the name of the field that differs. Measured on 30 December 2026 between two machines with different Intel CPUs, and with QEMU 6.2.0 and 8.2.2: 26 of 26 receipts held ([how](docs/agent-vm/verdict.md#another-machine)); AMD and ARM hosts are untested. Files left out of the tree (submodules, files that look like secrets) are named and counted, not compared. Then ask what flips the verdict: a minimal set of changed lines that gives the same failure on the passing side, or the seed, start time or variable a test depends on (the answer starts with UNCERTAIN unless the messages of both failures are complete, specific and equal; [verdict.md](docs/agent-vm/verdict.md), with a demo that takes under a minute). We have not found another tool that offers both on a machine without KVM; that is not proof that there is none.
- What else it does: an agent session can be recorded, replayed with the same console bytes and instruction count, and forked after a step into recorded branches ([five-minute demo](docs/demo.md)). A fork is refused when the steps before it do not repeat exactly, which is the case after a pytest run.
- What is not Coal's own: exact repetition comes from QEMU (TCG with an instruction counter) and works with a Linux guest too. We measured that, and a verdict can use a Linux kernel and image that you supply. [Picobox](https://arxiv.org/abs/2612.16603) (December 2026) has a small kernel of its own, runs container images, forks a whole VM and replays it exactly, on KVM, so at hardware speed, which emulation is not; where you have KVM, look at it first.
- Who it is for: people building or testing agent tooling who need to rerun a test or a session exactly, compare two continuations of it, or study how a program uses the Linux system call interface, and people who want a small kernel they can read (about 37,700 lines of kernel C).
- What it is not: not a hardened sandbox (see the [threat model](docs/security/model.md)), not the lightest (an idle sandbox takes tens of MiB of host memory, and most kernel work is done under one lock; see [limits](docs/limits.md) and [Coal against Docker, measured](docs/compare-docker.md)), not a Linux replacement (some system calls are missing), and not a service: it is maintained by one person.

## Try it

Without a compiler: `python3 tools/release/make_release.py --build-dir build` packs a build into one archive that needs only Python, QEMU and e2fsprogs on the machine it is unpacked on
([what is in it](docs/agent-vm/verdict.md#without-a-build)). No release has been published yet, so the first build is still your own:

Needs CMake 3.22+, NASM, an x86_64 GCC, `grub-mkrescue` with `xorriso` and `grub-pc-bin`, `mtools`,
`dosfstools`, QEMU and Python 3.9+ (`.devcontainer/Dockerfile` installs them).

```sh
cmake -S src/CoalOS -B build && cmake --build build
cmake --build build --target run
python3 tools/coal-gateway/examples/quickstart.py
```

1. Builds the kernel, the user programs, `disk.img` and `kernel.iso`.
2. Boots it in a QEMU window with the serial log on the terminal.
3. Starts the MCP server, boots a headless VM, runs `uname -a` in it over the agent link and shuts it down.

A successful quickstart prints a line like `booted in 1.2s; agentd is ready` (it also builds first when the build directory is empty) and then the command's result:

```
exit code: 0
--- stdout ---
Coal coal 0.2.0 #1 x86_64
hello from the guest
```

Any other output, or a non-zero exit status of the script, means it did not work. The script is run by the test kit as `smoke/quickstart`.

To use it from any MCP client, register `python3 tools/coal-mcp/server.py` as a stdio server (see [docs/agent-vm/gateway.md](docs/agent-vm/gateway.md) for the HTTP variant and the tool list).

## What works today

Status words: **works** means a test in the CI profile covers it. **Experimental** means it runs and has tests, but has
known gaps. **Not yet** means it is not built or does not work.

| Area | Status | What it is, and what is measured |
|---|---|---|
| Linux ABI | works | 225 entries in the system call table, with Linux numbers and struct layouts ([table](src/CoalOS/docs/syscalls.md)); some entries accept only some arguments. Threads (`clone`, futex), signals, `fork` with copy-on-write, file-backed `mmap` through a page cache, `epoll`, `AF_UNIX` sockets, user ids, groups and capabilities with the Linux permission checks. What is missing and which programs notice: [limits.md](docs/limits.md#missing-linux-features). Tests: `guest/abi_test`, `guest/syscall_test`, `guest/libc_test`. |
| Real programs | works | Each of these runs on the kernel and its output equals the host's: bash, coreutils, git, gcc with make -j2, python3 (unittest, sqlite3, multiprocessing, sockets), node 22 (http, child_process, worker_threads), cargo build and test ([workloads](docs/compat/workloads.md)). Tests: `coaltest distro`. Tests: `distro/git`, `distro/gcc`, `dynamic/dyn_basic_glibc`. |
| File systems | works | ext2 root on virtio-blk or ATA, FAT16/32, tmpfs, devfs, procfs, pipes. Clean cache uses free memory and gives it back under pressure. No journal: after a power cut an ext2 root may need `e2fsck`; a file replaced by a rename is then either the old or the new one. Tests: `guest/ext2_test`, `guest/fs_stress`, `guest/cache_test`, `ext2/crash_qemu`, `ext2/replace_host`. |
| Network | works, small | One Intel e1000 NIC behind QEMU user networking (NAT), IPv4, TCP, UDP, ICMP, DHCP, DNS. No TLS in the guest (`coal_download` fetches HTTPS on the host). virtio-net is not implemented. Tests: `net/syn_arp_loss`, `smoke/gateway_end_to_end`. |
| virtio | works | virtio-blk, console, rng and vsock on PCI; virtio-blk also on `microvm` (MMIO). The agent link can run over COM2, the virtio console or vsock. Tests: `gateway/protocol_virtio`, `gateway/protocol_vsock`. |
| Agent gateway | works | `tools/coal-gateway`: 48 MCP tools over stdio or Streamable HTTP (bearer token, optional OAuth). Run commands and background jobs with limits, read and write files, kernel log, snapshots, and with `coal_boot screen=true` a screen and a keyboard. A VM is a QEMU `microvm` unless something it needs is only on `pc` ([gateway.md](docs/agent-vm/gateway.md)): 27.8 instead of 37.4 MiB each for ten idle sandboxes. Optional: one shared gateway for many sandboxes (`COAL_GATEWAY_SHARED=1`), 23.8 MiB each ([memory.md](docs/agent-vm/memory.md)). Tests: `unit/gateway_http`, `fork/machine_types`, `smoke/quickstart`, `replay/mcp_fork`. |
| Whole-VM snapshot and fork | works | Copy a running VM into 1 to 64 children, nested. Measured once, QEMU TCG on a shared host: one child starts in 0.11 s, each further child costs about 18 MB, restoring a warm snapshot to a working agent takes 0.12 s against 1.26 s for a cold boot ([fork.md](docs/agent-vm/fork.md)). These are single runs, not averages. Tests: `fork/vm`. |
| Record and replay | works | A command or a multi-step session is recorded in a fresh guest and replays with the same console bytes and instruction count, with no host involved. A session can be forked after any step into recorded branches. The recorder verifies every recording by replaying it once. The link between host and guest is a pair of FIFOs with 1 MiB of room: if the host stops reading the guest's output for more than that, the recording may not replay (the recorder says so in the error) ([replay.md](docs/agent-vm/replay.md)). A session branched from a snapshot is recorded and replayed with the same start: 62 of 62 replays were exact. Recordings made while three busy loops compete for two host CPUs replayed 16 of 16 times (12 of 16 failed before the link moved to FIFOs). Tests: `replay/sessions`, `replay/branches`, `replay/load_sessions`. |
| Verdicts and receipts | works | `tools/coal verdict`, `verify` and `why`, and three MCP tools. The same case gave one result in 20 of 20 runs; a small pytest project takes about 4 s per verdict; one changed file of three was named in 14 runs (51 s). A receipt from one build was checked with a second build in another directory. One host, one QEMU version, one set of build tools. On ten real projects `why` gave 13 answers: 4 without a doubt, all right, and 9 marked uncertain, which are incomplete or longer than needed. Thread orders and the network are not covered ([verdict.md](docs/agent-vm/verdict.md)). Tests: `replay/verdict`, `replay/verdict_elsewhere`, `unit/gateway_verdict`. |
| Context from the host | works | `coal_context_mount` shows a host directory in the guest as `/ctx/<name>`. The tree appears at once; a file's data is fetched from the host when something opens it and verified against a manifest hash. Files with known secret names (`.env`, keys, `.ssh`, credential files) are withheld. One run on a 1229-file project (8.7 MB): `git status` fetched 6 files (57 KB), `make` with the distro gcc fetched 12 files, `pytest` fetched 123 files (1.8 MB). Changes come back only through `coal_context_diff` (a unified diff to review) and `coal_context_apply` (writes exactly that diff, refuses if the host file changed, keeps a `.coal-orig` backup). [context.md](docs/agent-vm/context.md) Tests: `unit/gateway_context`, `distro/context`, `replay/context`. |
| Testing | works | `coaltest` runs its CI profile (183 tests, all passed at the last full gate of `main`, 29 December 2026), each twice with identical results required, plus fuzzers, a debug kernel with UBSan, heap and lock checks, a race checker for code that runs without the big kernel lock ([racecheck](docs/testing/racecheck.md)), and an LTP syscall subset: 236 of its 764 test programs are on the known-failure list ([baseline](tools/testkit/baselines/ltp_known_failures.txt), not re-measured for this text). [testing](docs/testing/README.md) Tests: `unit/kit`, `unit/docs_check`. |
| SMP | experimental | `COAL_CPUS=N` gives a sandbox N CPUs (`coal.smp=N` on the kernel command line). User code runs in parallel; kernel code runs under one big lock, except reads of cached files. Off by default. Such a sandbox can be forked and snapshotted, but not recorded or replayed. Tests: `threads/thr_smp_musl`, `fork/vm_2cpus`. |
| Firecracker | not yet | The guest hooks for fork are written for it; nothing has been run on it. |
| KVM | experimental | The gateway and the test kit use it when `/dev/kvm` is usable (`COAL_ACCEL=tcg` or `kvm` decides). The boot tests passed on it (16 December 2026, nested in WSL2) and the [Docker comparison](docs/compare-docker.md) ran on it. The merge gate and record/replay use TCG. VirtualBox, Hyper-V and VMware are untested ([hypervisors](docs/run-on-hypervisors.md)). |
| Forking a session that has context mounts | not yet | The recorder refuses it. |
| Per-chunk fetch of context | not yet | A lazily mounted file is fetched whole when it is opened. |
| TLS, virtio-net, IPv6 | not yet | |

## Known limits

- Every number above is from one machine and one run unless it says otherwise. Boot and fork times depend on the host.
- Recording uses QEMU 8.2's record/replay: TCG with `-icount`, so guest time is instruction count, not wall time, and a recorded guest is slow.
  QEMU 8.2 cannot migrate out of a recording or a replay, so a branch of a recorded session is made by re-running its steps in a plain VM.
- A recorded session lives in a RAM root with no disk and no network.
- The big kernel lock limits SMP scaling (only reads of cached files do without it); `tools/bench/smp_scaling.sh` measures it.
- An unmodified program can still hit a system call that is missing or incomplete (see the syscall-gap list). The LTP baseline lists the cases known to differ from Linux.
- `coal_context_apply` checks the host file's identity right before it replaces it. There is no portable compare-and-rename, so a writer that wins the last few microseconds is
  overwritten (the backup keeps the file that was verified).
- File data and metadata reach the disk on `sync`, `fsync`, unmount and by a flush thread every 5 s; a hard reset can lose the last seconds.
- Not hardened: no seccomp, namespaces or capability set. Do not run hostile code and rely on the VM alone.

## Layout

```
src/CoalOS/boot, kernel, include     the kernel (core cpu drivers fs memory net process sync debug)
src/CoalOS/userspace                 libc, coalbox (BusyBox-style applets), sh, init, agentd, tests
src/CoalOS/docs                      ARCHITECTURE.md, syscalls.md, benchmarks.md
tools/coal                           verdicts, receipts and causes on the command line
tools/coal-gateway                   MCP gateway: tools, agent protocol client, fork, record/replay, context
tools/coal-mcp                       stdio entry point and its tests
tools/testkit                        coaltest: the test runner (admission control, --resume, --ci)
tools/harness, difftest, fuzz        host-driven tests, syscall differential tests against Linux, system call fuzzer
docs/agent-vm                        agent protocol, gateway, fork, replay, context, virtio
docs/compat, docs/testing, docs/security
docs/limits.md, docs/compare-docker.md, docs/run-on-hypervisors.md
```

Start with [ARCHITECTURE.md](src/CoalOS/docs/ARCHITECTURE.md). About 37,700 lines of kernel C and 23,000 lines of user-space C, tests included (`.c` files, counted with `wc`).

## Credits

- Tor Martin Kohle: kernel, memory management, processes, file systems, libc, shell, host tools
- Bjarte Wik: group member in IKT218
- Per-Arne Andersen: course template and build setup for IKT218 at UiA
- The [OSDev wiki](https://wiki.osdev.org) community

## License

MIT, see [LICENSE](LICENSE).
