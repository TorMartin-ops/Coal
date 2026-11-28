# Differential and external-suite testing

Tools: `tools/difftest/` (corpus, `difftest.py`, `fuzz.py`, `external/`). Machine-readable results: `docs/compat/difftest.json`.
Kernel under test: branch `vfs-tmpfs`, Linux x86_64 reference: the build host (static musl binaries on both sides).

## In the test kit

`coaltest difftest/corpus` and `difftest/fuzz` run the corpus and 40 fixed fuzzer seeds (length 20) inside one guest each
and compare the traces with the Linux host; both are deterministic (identical output under `--repeat 2`) and part of
`--ci`. Known divergences are in `tools/testkit/baselines/difftest_known_divergences.txt` (corpus) and
`difftest_fuzz_known.txt` (first divergence per seed); a new divergence or a listed one that no longer happens fails the
test. `coaltest difftest/ltp` (tag `long`, about 25 minutes, not in `--all` or `--ci`) runs LTP through the gateway, one
syscall directory per boot, against `ltp_known_failures.txt` in the same way.

## How it works

- `difftest.py` builds each `corpus/*.c` (static musl, raw `syscall`), runs it on the host and in Coal, normalises pids, addresses and times, and diffs the trace lines. A divergence is classified as *missing syscall* (Coal returns ENOSYS), *wrong errno*, *wrong semantics* (same call, different result) or *crash* (signal or missing output).
- `fuzz.py` generates seeded random file/descriptor scripts for `corpus/fsops.c`, runs host and Coal, and shrinks each new divergence signature (`op:host:coal`) with ddmin to a minimal script.
- `external/build.sh [OUTDIR]` builds the external suites reproducibly (sources cached in `~/.cache/coal-difftest`). `external/ltp.py` runs every test on the host (private PID namespace) and in Coal, and counts pass/fail/brok/conf per syscall.
- Everything that boots Coal takes the host-wide slot (`flock /tmp/coal-testkit/slots/0`) through `machine.py`. Suites are plain Python modules with `run(machine, ...)` returning JSON, so a test kit can call them later.

## libc-test

Not run. `git clone https://git.musl-libc.org/git/libc-test` fails from this host (the proxy answers 403), and no other mirror was tried. `build.sh` contains the clone, static build and per-test run; it prints "not reachable; skipped" and exits 0 when the clone fails. Re-run `build.sh` where the host is reachable; no kernel work depends on it.

## LTP (curated syscalls subset)

137 syscall directories, 645 test programs, LTP pinned to c4be3107, built static against musl. The LTP harness region (`tst_test.c`, a file-backed `MAP_SHARED` mapping) is patched at build time to shared anonymous memory because Coal has no shared file mappings; tests that re-exec with the checkpoint file still fail.

| | Linux | Coal before | Coal after |
|---|---:|---:|---:|
| tests passing | 567 | 9 (1.6%) | 292 (45.3%) |

Verdicts in Coal after: 292 pass, 97 fail, 184 brok, 59 conf, 6 timeout, 7 no result.

### Per syscall (directories where Linux passes at least one test)

| syscall | tests | pass on Linux | Coal before | Coal after |
|---|---:|---:|---:|---:|
| fcntl | 76 | 60 | 0 | 26 |
| pipe | 15 | 15 | 3 | 10 |
| open | 16 | 13 | 0 | 10 |
| mknod | 9 | 9 | 0 | 8 |
| pwrite | 8 | 8 | 0 | 8 |
| fork | 11 | 9 | 0 | 7 |
| dup | 7 | 7 | 0 | 7 |
| dup2 | 7 | 7 | 0 | 7 |
| stat | 8 | 8 | 0 | 6 |
| write | 6 | 6 | 0 | 6 |
| creat | 9 | 7 | 0 | 5 |
| getrandom | 5 | 5 | 0 | 5 |
| kill | 9 | 8 | 1 | 4 |
| lstat | 6 | 6 | 0 | 4 |
| pselect | 6 | 6 | 0 | 4 |
| signal | 6 | 6 | 0 | 4 |
| statfs | 6 | 6 | 0 | 4 |
| chown | 10 | 5 | 0 | 4 |
| setrlimit | 6 | 5 | 0 | 4 |
| writev | 6 | 5 | 0 | 4 |
| fstat | 4 | 4 | 0 | 4 |
| ftruncate | 6 | 4 | 0 | 4 |
| getegid | 4 | 4 | 0 | 4 |
| pread | 4 | 4 | 0 | 4 |
| read | 4 | 4 | 0 | 4 |
| truncate | 4 | 4 | 0 | 4 |
| chmod | 7 | 7 | 0 | 3 |
| fchmod | 6 | 6 | 0 | 3 |
| mkdir | 5 | 5 | 0 | 3 |
| nice | 5 | 5 | 0 | 3 |
| unlink | 5 | 5 | 0 | 3 |
| getcwd | 4 | 4 | 0 | 3 |
| link | 4 | 4 | 0 | 3 |
| lseek | 4 | 4 | 0 | 3 |
| poll | 4 | 4 | 0 | 3 |
| select | 4 | 4 | 0 | 3 |
| fchdir | 3 | 3 | 0 | 3 |
| getrlimit | 3 | 3 | 0 | 3 |
| setgid | 6 | 3 | 0 | 3 |
| setuid | 6 | 3 | 0 | 3 |
| mmap | 23 | 23 | 0 | 2 |
| rename | 14 | 14 | 0 | 2 |
| preadv | 6 | 6 | 0 | 2 |
| pwritev | 6 | 6 | 0 | 2 |
| bind | 6 | 5 | 0 | 2 |
| access | 4 | 4 | 0 | 2 |
| fstatfs | 4 | 4 | 0 | 2 |
| fsync | 4 | 4 | 0 | 2 |
| chdir | 3 | 3 | 0 | 2 |
| fdatasync | 3 | 3 | 0 | 2 |
| rmdir | 3 | 3 | 0 | 2 |
| wait4 | 3 | 3 | 0 | 2 |
| brk | 2 | 2 | 0 | 2 |
| close | 2 | 2 | 0 | 2 |
| connect | 3 | 2 | 0 | 2 |
| dup3 | 2 | 2 | 0 | 2 |
| exit | 2 | 2 | 1 | 2 |
| geteuid | 4 | 2 | 0 | 2 |
| getgid | 4 | 2 | 0 | 2 |
| getpgid | 2 | 2 | 0 | 2 |
| getppid | 2 | 2 | 0 | 2 |
| getsid | 2 | 2 | 0 | 2 |
| getuid | 4 | 2 | 0 | 2 |
| rt_sigaction | 3 | 2 | 0 | 2 |
| sigaltstack | 2 | 2 | 1 | 2 |
| symlink | 3 | 2 | 0 | 2 |
| tkill | 2 | 2 | 0 | 2 |
| wait | 2 | 2 | 0 | 2 |
| waitpid | 11 | 11 | 0 | 1 |
| setsockopt | 11 | 8 | 0 | 1 |
| madvise | 11 | 7 | 0 | 1 |
| utime | 7 | 7 | 0 | 1 |
| mprotect | 5 | 5 | 0 | 1 |
| clock_nanosleep | 4 | 4 | 0 | 1 |
| munmap | 3 | 3 | 0 | 1 |
| nanosleep | 3 | 3 | 0 | 1 |
| sysinfo | 3 | 3 | 0 | 1 |
| uname | 3 | 3 | 0 | 1 |
| gettimeofday | 2 | 2 | 0 | 1 |
| mkdirat | 2 | 2 | 0 | 1 |
| openat | 5 | 2 | 0 | 1 |
| readv | 2 | 2 | 0 | 1 |
| setpgid | 4 | 2 | 0 | 1 |
| shutdown | 2 | 2 | 0 | 1 |
| sigaction | 2 | 2 | 1 | 1 |
| socket | 2 | 2 | 0 | 1 |
| socketpair | 2 | 2 | 0 | 1 |
| times | 2 | 2 | 0 | 1 |
| vfork | 2 | 2 | 0 | 1 |
| accept4 | 1 | 1 | 0 | 1 |
| clock_getres | 1 | 1 | 0 | 1 |
| getpgrp | 1 | 1 | 0 | 1 |
| getpid | 1 | 1 | 0 | 1 |
| listen | 1 | 1 | 1 | 1 |
| readlink | 2 | 1 | 0 | 1 |
| rt_sigprocmask | 2 | 1 | 0 | 1 |
| sbrk | 3 | 1 | 0 | 1 |
| sched_yield | 1 | 1 | 1 | 1 |
| time | 1 | 1 | 0 | 1 |
| umask | 1 | 1 | 0 | 1 |
| unlinkat | 1 | 1 | 0 | 1 |
| mremap | 9 | 9 | 0 | 0 |
| prctl | 10 | 7 | 0 | 0 |
| alarm | 5 | 5 | 0 | 0 |
| clock_gettime | 5 | 5 | 0 | 0 |
| mlock | 5 | 4 | 0 | 0 |
| msync | 4 | 4 | 0 | 0 |
| accept | 3 | 3 | 0 | 0 |
| tgkill | 3 | 3 | 0 | 0 |
| getcpu | 2 | 2 | 0 | 0 |
| getdents | 2 | 2 | 0 | 0 |
| getitimer | 2 | 2 | 0 | 0 |
| getpriority | 2 | 2 | 0 | 0 |
| getrusage | 5 | 2 | 0 | 0 |
| getsockopt | 2 | 2 | 0 | 0 |
| gettid | 2 | 2 | 0 | 0 |
| munlock | 2 | 2 | 0 | 0 |
| pause | 2 | 2 | 0 | 0 |
| pipe2 | 4 | 2 | 0 | 0 |
| send | 2 | 2 | 0 | 0 |
| sendmsg | 3 | 2 | 0 | 0 |
| sendto | 3 | 2 | 0 | 0 |
| setitimer | 2 | 2 | 0 | 0 |
| setpriority | 2 | 2 | 0 | 0 |
| sigsuspend | 2 | 2 | 0 | 0 |
| arch_prctl | 1 | 1 | 0 | 0 |
| exit_group | 1 | 1 | 0 | 0 |
| getpeername | 1 | 1 | 0 | 0 |
| getsockname | 1 | 1 | 0 | 0 |
| ppoll | 1 | 1 | 0 | 0 |
| recv | 1 | 1 | 0 | 0 |
| recvfrom | 1 | 1 | 0 | 0 |
| recvmsg | 3 | 1 | 0 | 0 |
| setsid | 1 | 1 | 0 | 0 |
| sigpending | 1 | 1 | 0 | 0 |
| sigprocmask | 1 | 1 | 0 | 0 |
| utimes | 1 | 1 | 0 | 0 |

### Largest remaining LTP blockers (tests affected, Coal after)

| tests | blocker | needs |
|---:|---|---|
| 40 | `TBROK: Failed to acquire device` | block-device and mount support; out of scope |
| 18 | `TBROK: tst_checkpoint_wait(N, N) failed: ENOSYS (N)` | see `fcntl/fcntl15` |
| 15 | `TBROK: Cannot parse kernel .config` | /proc/config.gz or /boot/config; tests are skipped on Linux when absent |
| 11 | `TBROK: mount((null), mntpoint, tmpfs, N, N) failed: EBUSY (N)` | see `access/access04` |
| 6 | `TBROK: mmap(N,N,PROT_READ | PROT_WRITE(N),N,N,N) failed: ENOSYS (N)` | see `madvise/madvise01` |
| 3 | `TFAIL: alarm(N) retval N != N: ENOSYS (N)` | see `alarm/alarm02` |
| 3 | `TBROK: pthread_create(NxNfffffffcN,N,NxN,NxNfffffffcN) failed: EAGAIN/EWOULDBLOCK` | see `bind/bind05` |
| 3 | `TBROK: mmap(N,N,PROT_READ(N),N,N,N) failed: ENOSYS (N)` | see `madvise/madvise02` |
| 3 | `TBROK: mlock() failed: ENOSYS (N)` | see `mlock/mlock05` |
| 2 | `TBROK: setgroups(N, NxNfN) failed: ENOSYS (N)` | see `chmod/chmod05` |
| 2 | `TBROK: getgrnam(daemon) failed: SUCCESS (N)` | see `chmod/chmod07` |
| 2 | `TFAIL: fcntl(N, F_SETLK, flock) expected EINVAL: EBADF (N)` | see `fcntl/fcntl13` |

## Syscall corpus

30 programs (20 area programs, 10 regression programs), 1369 trace lines, 76 diverging (6%). Each `reg_*` program is a divergence that existed on the base commit and is now clean. Divergences are counted from `tools/testkit/baselines/difftest_known_divergences.txt`; a program with no row below has none.

### Per program

| program | trace lines | diverging | missing syscall | wrong errno | wrong semantics | other |
|---|---:|---:|---:|---:|---:|---:|
| dirs | 53 | 0 | 0 | 0 | 0 | 0 |
| errno | 106 | 21 | 17 | 0 | 4 | 0 |
| fd | 50 | 0 | 0 | 0 | 0 | 0 |
| files | 92 | 0 | 0 | 0 | 0 | 0 |
| ids | 52 | 14 | 7 | 0 | 7 | 0 |
| isock | 59 | 4 | 0 | 2 | 2 | 0 |
| locks | 103 | 0 | 0 | 0 | 0 | 0 |
| mmap | 56 | 14 | 7 | 0 | 5 | 2 |
| path | 91 | 1 | 0 | 0 | 1 | 0 |
| perm | 71 | 0 | 0 | 0 | 0 | 0 |
| pipes | 42 | 2 | 0 | 0 | 2 | 0 |
| poll | 29 | 1 | 1 | 0 | 0 | 0 |
| proc | 28 | 2 | 0 | 2 | 0 | 0 |
| random | 26 | 0 | 0 | 0 | 0 | 0 |
| reg_chmod | 15 | 0 | 0 | 0 | 0 | 0 |
| reg_cloexec | 15 | 0 | 0 | 0 | 0 | 0 |
| reg_creds | 6 | 0 | 0 | 0 | 0 | 0 |
| reg_fdflags | 26 | 0 | 0 | 0 | 0 | 0 |
| reg_mmap_file | 10 | 0 | 0 | 0 | 0 | 0 |
| reg_mmap_shared | 4 | 0 | 0 | 0 | 0 | 0 |
| reg_procfs | 7 | 0 | 0 | 0 | 0 | 0 |
| reg_rlimit_cpu | 6 | 0 | 0 | 0 | 0 | 0 |
| reg_sigreturn_regs | 3 | 0 | 0 | 0 | 0 | 0 |
| reg_truncate | 26 | 0 | 0 | 0 | 0 | 0 |
| rlimit | 45 | 0 | 0 | 0 | 0 | 0 |
| signals | 54 | 4 | 1 | 0 | 3 | 0 |
| time | 39 | 13 | 6 | 0 | 7 | 0 |
| usock | 63 | 0 | 0 | 0 | 0 | 0 |
| usock2 | 65 | 0 | 0 | 0 | 0 | 0 |
| vfsat | 127 | 0 | 0 | 0 | 0 | 0 |

### Per syscall (top 30 of 54)

| syscall | divergences | kinds | programs |
|---|---:|---|---|
| clock_gettime | 6 | wrong semantics 6 | time |
| mmap | 4 | wrong semantics 2, missing syscall 1, missing line 1 | mmap |
| prctl | 4 | missing syscall 4 | errno, ids |
| getrusage | 3 | missing syscall 3 | time |
| mremap | 3 | missing syscall 2, missing line 1 | mmap |
| fcntl | 2 | wrong semantics 2 | pipes |
| getitimer | 2 | missing syscall 2 | time |
| open | 2 | wrong semantics 2 | ids |
| read | 2 | wrong semantics 2 | errno |
| readlink | 2 | wrong semantics 2 | ids |
| stat | 2 | wrong semantics 2 | ids, path |
| write | 2 | wrong semantics 1, wrong errno 1 | errno, isock |
| SO_ACCEPTCONN=1 | 1 | wrong semantics 1 | isock |
| alarm | 1 | missing syscall 1 | time |
| capget | 1 | missing syscall 1 | errno |
| chroot | 1 | missing syscall 1 | errno |
| clock_nanosleep | 1 | wrong semantics 1 | time |
| epoll_create1 | 1 | missing syscall 1 | errno |
| eventfd2 | 1 | missing syscall 1 | errno |
| execve | 1 | wrong errno 1 | proc |
| futex | 1 | missing syscall 1 | errno |
| getcpu | 1 | missing syscall 1 | ids |
| getdents | 1 | missing syscall 1 | errno |
| getgroups | 1 | wrong semantics 1 | ids |
| getsockopt | 1 | wrong semantics 1 | isock |
| inotify_init1 | 1 | missing syscall 1 | errno |
| madvise | 1 | wrong semantics 1 | mmap |
| memfd_create | 1 | missing syscall 1 | errno |
| mlock | 1 | missing syscall 1 | mmap |
| mprotect | 1 | wrong semantics 1 | mmap |

The FAT root still cannot hold hard links, symbolic links, owners or arbitrary modes, so the `/etc/passwd` mode (0755 instead of 0644) and the other root-file comparisons stay listed; everything under `/tmp` runs on tmpfs and matches Linux. The `vfsat`, `locks`, `perm` and `usock2` programs cover the `*at` family, record and `flock` locks, permission checks and AF_UNIX details with no divergence.

## Fuzzer (seeds 1-40, length 20)

All 40 seeds are clean on this kernel: the rename of `.`, `rmdir .` and `link` divergences found earlier are fixed by the VFS, and `difftest_fuzz_known.txt` records no divergence.

## Fixes made (each with a corpus regression program)

| commit | effect | regression |
|---|---|---|
| Make bool a real _Bool | O_CLOEXEC lost in open, pipe2, dup3 (`bool` was `unsigned char`) | `reg_cloexec` |
| Add creat, truncate, ftruncate, umask, dup3, chown; honest fcntl flags, EINVAL for bad access modes | many ENOSYS | `reg_truncate`, `reg_fdflags` |
| Add chmod and fchmod backed by the FAT read-only attribute | only the owner write bit is stored | `reg_chmod` |
| Share MAP_SHARED anonymous pages across fork | LTP library could not start | `reg_mmap_shared` |
| Map private files by copy, ignore fd for anonymous mmap | 18+ LTP tests used fd 0 with MAP_ANONYMOUS | `reg_mmap_file` |
| Add nobody user and group file | `getpwnam(nobody)` | none (rootfs) |
| Track real and effective ids, add set*uid/set*gid family | ids were constant root; ids are kept but not enforced | `reg_creds` |
| Add /proc/cpuinfo, /proc/PID/stat, pid_max; real ids in status | LTP helpers; stat fields past the 7th read 0 | `reg_procfs` |
| Check the ftruncate length before the descriptor | errno order | `reg_truncate` |
| Add the dentry/inode VFS, tmpfs, the `*at` family, permissions, locks, RLIMIT_NOFILE/FSIZE and AF_UNIX | `/tmp` behaves like Linux; symlink, hard link and chmod pass in conformance | `vfsat`, `locks`, `perm`, `usock2` |

## Ranked next steps (by programs or tests unblocked)

1. futex (+ `set_robust_list`, `rseq`, `clone3` threads): unblocks the LTP checkpoint tests and every threaded program.
2. Block devices for LTP (`Failed to acquire device`, loop and mkfs) and `/proc/config.gz`: the two largest remaining LTP blockers.
3. Links, owners and modes on the FAT root, or a writable root: the last `path` and `ids` divergences.
4. alarm/setitimer/getitimer with SIGALRM, `ppoll`, `getrusage`, more clock ids, `mlock`/`msync`/`mremap`, shared file mappings.
5. Leases (`F_SETLEASE`), `O_TMPFILE`, collection of in-flight AF_UNIX descriptor cycles.
