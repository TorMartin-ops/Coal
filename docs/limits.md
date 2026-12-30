# Known limits

Coal is a research prototype. These are the limits that matter if you consider using it. Every number is from one machine and one run
unless it says otherwise.

## One big kernel lock

Kernel code runs under one lock (the BKL). User code runs in parallel on all CPUs; page faults and almost all system calls do not.
The exception is `read` of file data that is already cached: with several CPUs it runs without the lock
(`kernel/cpu/syscall_fast.c`). The rest has not been split into per-subsystem locks.

Consequence: more CPUs help programs that compute, and help kernel-heavy work little. SMP is off by default (`COAL_CPUS=N` in the gateway,
`coal.smp=N` on the kernel command line). An SMP guest can be forked and snapshotted, but not recorded or replayed.

What the lock-free read changed: `rg -j4` over the Django 4.2 source on 4 CPUs holds the lock for 70.7 million guest instructions instead of 116.9 million.

What a second CPU costs (TCG on a 2-core host, 25 December 2026): 0.6 MiB of host memory, no measurable CPU time when idle, and a slower
short command: one `echo` took 3.1 ms instead of 2.0 ms on `pc`. It has not been measured under KVM.

Under KVM on a host with 20 CPUs (29 December 2026) four guest CPUs made file work much slower than one: unpacking a tree of 6,725 files took 5.9 s
instead of 0.5, and `rg` over it 1.8 s instead of 0.04. Use one CPU unless the work is computation.

## Older SMP numbers

From before the lock-free read and before the boot CPU halted while it waits for the lock; not measured again since.

Measured with `thr_torture_musl` (many threads that map, unmap, fork and spawn; the kernel-heavy case) on a **2-core host**. The guest's 4 CPUs
therefore share 2 host cores, and the host was also running other jobs, so the timings are rough. Source: the tlb-lazy measurement notes
(`reports/tlb_lazy.md`, not part of this repository).

| thr_torture_musl, one run | 2 guest CPUs | 4 guest CPUs | 4 CPUs / 2 CPUs |
|---|---|---|---|
| before the TLB and lock-wait changes (14c42c8) | 0.84 s | 86.9 s | 103x |
| after them (ranged TLB shootdowns, CPUs waiting for the lock marked stale instead of interrupted, waiters halt after 100 spins) | 0.46 s | 4.84 s | 10.6x |

How to read this:

- The test runs twice the work at 4 CPUs (2 threads per CPU). With the same work (8 threads) the figures were 0.95 s at 2 CPUs and 5.76 s at 4: 6 times slower, not faster.
- At 4 CPUs the lock was held for 38 % of the wall time while CPUs waited for it 76 % of their time. Much of that comes from running 4 guest CPUs on 2 host cores: a CPU that waits for the lock waits for the host to schedule the next one.
- The same-work figures jumped as soon as guest CPUs outnumbered host cores (3 on 2), not with the CPU count as such.
- No measurement here shows a speed-up from more CPUs. A host with as many free cores as guest CPUs has not been measured. `tools/bench/smp_scaling.sh` measures it; it needs such a host.

## Speed: TCG and KVM

The merge gate runs on QEMU's software translator (TCG), and record and replay need it: QEMU 8.2 records only TCG with `-icount`.
Guest time is then the instruction count, not wall time, and a recorded guest is slow. In the demo ([demo.md](demo.md)) the recorded session
of one commit, one compile and one program run was 178 million guest instructions and its replay took 5 s on a 2-core host (21 s on the first, cold-cache run).

Without recording, the gateway and the test kit use KVM when `/dev/kvm` is usable. KVM has been run on one machine, nested in WSL2: the boot
tests ([run-on-hypervisors.md](run-on-hypervisors.md)) and a comparison with Docker ([compare-docker.md](compare-docker.md)). It is not part of
the merge gate. The Firecracker hooks for fork are written and have not been run.

## Host memory

An idle sandbox takes 47 MiB of host memory, or 28 MiB each when ten run (TCG, without its code buffer); with `COAL_GATEWAY_SHARED=1` ten
take 24 MiB each. On the `pc` machine, which a screen, a keyboard or a network card needs, it is 63 and 37. A container takes far less. Memory that a sandbox has used and freed goes back to
the host after some seconds; cached files stay ([memory.md](agent-vm/memory.md)).

## Record, replay and fork

- A recorded session runs in a RAM root with no disk and no network.
- QEMU 8.2 cannot migrate out of a recording or a replay, so a branch is made by re-running the parent's steps in a plain VM. The fork is refused when the audit lines of that second run differ from the recorded ones.
- A bundle replays only with the kernel and disk image it was recorded with.
- A replay shows that the manifest and the recording agree. It does not show that the recording was made honestly: whoever makes a bundle chooses what to record.
- Only exec steps are verified by hash. File reads and writes in a session leave an audit line with an id and the guest clock, but no result hash.
- A session that mounted host context cannot be forked.
- The link between host and guest is a pair of FIFOs with 1 MiB of room. If the host stops reading the guest's output for more than that, the recording may not replay; the recorder reports it.

## Verdicts and receipts

- A receipt can be checked only with the same kernel and base image. Both come from a build of this repository, or from one release archive. Builds in two directories of one host give the same bytes; builds with other versions of the compiler, `nasm`, binutils or e2fsprogs have not been compared. With one archive, two Intel CPUs and QEMU 6.2.0 and 8.2.2 gave the same results; AMD and ARM hosts are untested.
- `SAME` does not cover the contents of files that were left out of the tree: submodules, links that leave the tree and files that look like secrets (tracked ones only for the MCP tools). The answer names them and the receipt counts them. Files that git ignores are only named.
- A directory and its commit have different hashes when git changes files on checkout (`eol=crlf`, LFS) or in a sparse checkout. Compare `DIR@REV` with `DIR@REV` then.
- `coal why` finds a minimal set of changes that gives the same failure on the passing side; that is not always the cause. It knows a failure by exit status, failed tests and their messages. Two bugs with the same words look the same to it: where messages are missing, cut or bare the answer starts with `UNCERTAIN`. A renamed file is one deleted and one added file to it, so its answer can be a whole file.
- `coal why` runs each input once. It finds causes in files, seed, start time and variables. It does not search thread orders, and there is no network.
- A tree of at most about 50 MiB and about 11,000 files fits into the `python` image. Python packages other than pytest must be part of the tree, or of an image of your own.
- A guest second is 15.6 million instructions: time limits inside tests can be hit here and not elsewhere.

## Missing Linux features

Coal has 225 entries in its system call table ([table](../src/CoalOS/docs/syscalls.md)), and some accept only some arguments.

Missing, and programs stop or lose a function without it:

- `inotify`: Vite, webpack, node's `fs.watch` and Gradle's daemon never see an edit, or fail. Polling works where the program has it (`CHOKIDAR_USEPOLLING=1`, Gradle `--no-watch-fs`).
- `ptrace`: no `gdb`, no `strace`; a program built with `-fsanitize=address` needs `ASAN_OPTIONS=detect_leaks=0`.
- Pseudo-terminals (`/dev/ptmx`, `/dev/pts`) and job control stops: no `tmux`, `script` or `pexpect`; Ctrl-Z does nothing.
- `AF_NETLINK`: node's `os.networkInterfaces()` throws and `getifaddrs` fails. The interface ioctls work.
- Headless Chromium prints a page with `--no-zygote` (tried with `--no-sandbox --dump-dom`); without it, its zygote child never answers and it aborts. The cause is not known.
- IPv6, also `::1`: a server that insists on `[::]` does not start.
- `seccomp`, namespaces (`unshare`, `setns`) and cgroups: no container runs inside Coal, and capabilities and user ids are the only separation between processes.
- Setuid programs run without the owner's rights (`sudo`; `su` works for root only). System V semaphores and message queues.

Missing, and no program we tried needed it (each has a fallback): `rseq`, `io_uring`, `pidfd_open` and `pidfd_send_signal`, `waitid`, `fadvise64`, `memfd_create`, `membarrier`, `splice`, `openat2`, `fanotify`, `userfaultfd`, `bpf`, `perf_event_open`.

`chroot`, `settimeofday`, `clock_settime`, `sethostname` and `setdomainname` are in the table but return `ENOSYS` to root (`EPERM` to others).

Other gaps:

- Network: one e1000 NIC, only on the `pc` machine, so by default a sandbox has no network card ([gateway.md](agent-vm/gateway.md)). IPv4 only, no virtio-net, no firewall. `coalbox wget` has no TLS; programs that bring their own do. A UDP datagram is at most 1472 bytes, also on loopback (`EMSGSIZE`). TCP has no window scaling. The buffers of all TCP connections together take at most a quarter of memory; a write beyond that is `ENOBUFS`.
- Many TCP connections make each new one slower: opening one, choosing its port and counting the listener's half-open ones look through the whole
  table (at most 8192), with interrupts off. A connect, accept and close took 1.0 ms of guest time with no other connection held and 6.8 ms with 1,600
  (TCG, 64 ns per instruction, 29 December 2026); on Linux the time does not grow. Data on open connections is not affected.
- Capabilities are per thread and decide what is allowed, but files have none, and there is no way to gain any but being uid 0. Root has all of them but `CAP_SYS_RESOURCE`: nobody can raise a hard resource limit (`ulimit -n` stops at 4096). `/proc/<pid>/status` shows the first 64 supplementary groups.
- `/proc/stat` and `getrusage` count all CPU time as user time.
- A System V segment lives on `/dev/shm`: it counts against that file system's size, and `/dev/shm` cannot be unmounted while one exists.
- File systems: ext2 without a journal (after a power cut the root may need `e2fsck`), FAT16/32, tmpfs, devfs, procfs. File data reaches the disk on `sync`, `fsync`, unmount and by a flush thread every 5 s; a hard reset can lose the last seconds. A file that was being written at that moment can come back shorter, with holes, or after `e2fsck` padded with zeros to the end of its last block; a file replaced by a rename is either the old or the new one. It never shows data that was not written to it (file data goes to the disk before the block pointers and the size, and the power-cut tests check it on a disk whose free blocks carry a mark).
- Long-tail kernel behaviour differs from Linux in places. The LTP subset is run against a known-failure list: 236 of its 764 test programs are on it ([baseline](../tools/testkit/baselines/ltp_known_failures.txt)), and the list has not been regenerated since the last fixes.
- At most 16 CPUs (`MAX_CPUS`), and SMP is experimental.
- Programs that need one of the missing calls without a fallback fail. glibc programs such as git, gcc and python3 run because they fall back where it matters; that is a property of those programs, not a promise for others. [syscall-gap.md](compat/syscall-gap.md) lists what a sample of workloads needed (generated 26 December 2026).

## Security

Not a hardened sandbox. See [security/model.md](security/model.md).
