# Known limits

Coal is a research prototype. These are the limits that matter if you consider using it. Every number is from one machine and one run
unless it says otherwise.

## One big kernel lock

Kernel code runs under one lock (the BKL). User code runs in parallel on all CPUs; system calls, page faults and most kernel work do not.
The lock has not been split into per-subsystem locks.

Consequence: more CPUs do not make kernel-heavy work faster. SMP is off by default (`coal.smp=N` turns it on), and an SMP guest cannot be
recorded, replayed or forked.

## SMP numbers, as measured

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

## Speed: QEMU TCG, no KVM

Everything is tested on QEMU's software translator (TCG). Record and replay need it: QEMU 8.2 records only TCG with `-icount`.
Guest time is then the instruction count, not wall time, and a recorded guest is slow. In the demo ([demo.md](demo.md)) the recorded session
of one commit, one compile and one program run was 178 million guest instructions and its replay took 5 s on a 2-core host (21 s on the first, cold-cache run).

There is no KVM mode. `coaltest --accel kvm` is accepted and runs each test once, but it is not part of any gate and has not been run in CI,
and QEMU's record and replay need TCG. The Firecracker hooks for fork are written and have not been run.

## Record, replay and fork

- A recorded session runs in a RAM root with no disk and no network.
- QEMU 8.2 cannot migrate out of a recording or a replay, so a branch is made by re-running the parent's steps in a plain VM. The fork is refused when the audit lines of that second run differ from the recorded ones.
- A bundle replays only with the kernel and disk image it was recorded with.
- Only exec steps are verified by hash. File reads and writes in a session leave an audit line with an id and the guest clock, but no result hash.
- A session that mounted host context cannot be forked.
- The link between host and guest is a pair of FIFOs with 1 MiB of room. If the host stops reading the guest's output for more than that, the recording may not replay; the recorder reports it.

## Missing Linux features

Coal implements over 200 system call entries ([table](../src/CoalOS/docs/syscalls.md)), and some accept only some arguments. These are not in the table:

- `rseq`, `io_uring`, `pidfd_open` and `pidfd_send_signal`, `waitid`, `inotify` and `fanotify`, `memfd_create`, `userfaultfd`, `bpf`, `perf_event_open`, `ptrace`, `capget` and `capset`
- `seccomp`, namespaces (`unshare`, `setns`) and cgroups: there is no isolation between processes beyond user ids
- `chroot`, `settimeofday` and `sethostname` return `ENOSYS`

Other gaps:

- Network: one e1000 NIC, IPv4 only. No IPv6, no TLS in the guest, no virtio-net, no firewall.
- File systems: ext2 without a journal (after a power cut the root may need `e2fsck`), FAT16/32, tmpfs, devfs, procfs. File data reaches the disk on `sync`, `fsync`, unmount and by a flush thread every 5 s; a hard reset can lose the last seconds. A file that was being written at that moment can come back shorter, with holes, or after `e2fsck` padded with zeros to the end of its last block; it never shows data that was not written to it (file data goes to the disk before the block pointers and the size, and the power-cut tests check it on a disk whose free blocks carry a mark).
- Long-tail kernel behaviour differs from Linux in places. The LTP subset is run against a known-failure list: 236 of its 764 test programs are on it ([baseline](../tools/testkit/baselines/ltp_known_failures.txt)), and the list has not been regenerated since the last fixes.
- At most 16 CPUs (`MAX_CPUS`), and SMP is experimental.
- Programs that need one of the missing calls without a fallback fail. glibc programs such as git, gcc and python3 run because they fall back where it matters; that is a property of those programs, not a promise for others. [syscall-gap.md](compat/syscall-gap.md) lists what a sample of workloads needed (it was generated before several calls were added, so it overstates the gap).

## Security

Not a hardened sandbox. See [security/model.md](security/model.md).
