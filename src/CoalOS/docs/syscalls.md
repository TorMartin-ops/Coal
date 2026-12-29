# System calls

Coal OS implements the Linux x86_64 system call ABI: `syscall`, number in RAX,
arguments in RDI, RSI, RDX, R10, R8, R9, result or `-errno` in RAX (RCX and R11 are clobbered), Linux
numbers and Linux struct layouts (`struct stat`, `linux_dirent64`, `timespec`, `sigaction`,
`rt_sigframe`, `msghdr`, `sockaddr`, `rlimit`, `sysinfo`, `utsname` with machine `x86_64`).
The kernel entry in `kernel/cpu/syscall.asm` builds the frame the interrupt gates build.
The vDSO serves `clock_gettime`, `gettimeofday`, `time` and `getcpu` without a system call. There
is one table, `syscall_table` in `kernel/cpu/syscall.c`; any number not listed below returns `-ENOSYS`.
The table below is generated from it. `scripts/check_syscall_numbers.sh`
compares `include/libc/syscall_numbers.h` with the Linux headers.

| Number | Name | Handler | Note |
|---:|---|---|---|
| 0 | read | `sc_read` |  |
| 1 | write | `sc_write` |  |
| 2 | open | `sc_open` |  |
| 3 | close | `sc_close` |  |
| 4 | stat | `sc_stat` |  |
| 5 | fstat | `sc_fstat` |  |
| 6 | lstat | `sc_stat` | does not follow a final symbolic link |
| 7 | poll | `sc_poll` |  |
| 8 | lseek | `sc_lseek` |  |
| 9 | mmap | `sc_mmap` | anonymous, and regular files through the page cache (`MAP_SHARED` and `MAP_PRIVATE`); other descriptors with a read operation are copied in |
| 10 | mprotect | `sc_mprotect` | splits VMAs; PROT_NONE pages fault |
| 11 | munmap | `sc_munmap` |  |
| 12 | brk | `sc_brk` |  |
| 13 | rt_sigaction | `sc_rt_sigaction` | a handler without SA_RESTORER is accepted; delivering it kills the process with SIGSEGV, as on Linux |
| 14 | rt_sigprocmask | `sc_rt_sigprocmask` |  |
| 15 | rt_sigreturn | `sc_rt_sigreturn` |  |
| 16 | ioctl | `sc_ioctl` |  |
| 17 | pread64 | `sc_pread64` |  |
| 18 | pwrite64 | `sc_pwrite64` |  |
| 19 | readv | `sc_readv` |  |
| 20 | writev | `sc_writev` |  |
| 21 | access | `sc_access` |  |
| 22 | pipe | `sc_pipe` |  |
| 23 | select | `sc_select` | descriptors below 1024 |
| 24 | sched_yield | `sc_sched_yield` |  |
| 25 | mremap | `sc_mremap` | private anonymous memory; growing may move the pages; `MREMAP_FIXED` is `ENOSYS` |
| 26 | msync | `sc_msync` | argument checks only; nothing is shared file-backed |
| 28 | madvise | `sc_madvise` | `MADV_DONTNEED` zeroes private anonymous pages; other advice is checked and ignored |
| 29 | shmget | `sc_shmget` | the segment is an unnamed file on `/dev/shm`; no huge pages |
| 30 | shmat | `sc_shmat` | `SHM_RDONLY`, `SHM_RND`, `SHM_REMAP`, `SHM_EXEC` |
| 31 | shmctl | `sc_shmctl` | `IPC_STAT`, `IPC_SET`, `IPC_RMID`, `IPC_INFO`, `SHM_INFO`, `SHM_STAT`, `SHM_LOCK`, `SHM_UNLOCK` (only the mark) |
| 32 | dup | `sc_dup` |  |
| 33 | dup2 | `sc_dup2` |  |
| 34 | pause | `sc_pause` |  |
| 35 | nanosleep | `sc_nanosleep` |  |
| 36 | getitimer | `sc_getitimer` | `ITIMER_REAL` only |
| 37 | alarm | `sc_alarm` |  |
| 38 | setitimer | `sc_setitimer` | `ITIMER_REAL` only; one timer per process, delivered to the group |
| 39 | getpid | `sc_getpid` |  |
| 40 | sendfile | `sc_sendfile` | file or socket to file or socket, in-kernel copy |
| 41 | socket | `sc_socket` |  |
| 42 | connect | `sc_connect` |  |
| 43 | accept | `sc_accept` |  |
| 44 | sendto | `sc_sendto` |  |
| 45 | recvfrom | `sc_recvfrom` |  |
| 46 | sendmsg | `sc_sendmsg` |  |
| 47 | recvmsg | `sc_recvmsg` |  |
| 48 | shutdown | `sc_shutdown` |  |
| 49 | bind | `sc_bind` |  |
| 50 | listen | `sc_listen` |  |
| 51 | getsockname | `sc_getsockname` |  |
| 52 | getpeername | `sc_getpeername` |  |
| 53 | socketpair | `sc_socketpair` | AF_UNIX stream, dgram and seqpacket |
| 54 | setsockopt | `sc_setsockopt` |  |
| 55 | getsockopt | `sc_getsockopt` |  |
| 56 | clone | `sc_clone` | `CLONE_VM`, `FS`, `FILES`, `SIGHAND`, `THREAD`, `SYSVSEM`, `SETTLS`, `PARENT_SETTID`, `CHILD_SETTID`, `CHILD_CLEARTID`, `VFORK`, `PARENT`; namespaces are `EINVAL` |
| 57 | fork | `sc_fork` |  |
| 58 | vfork | `sc_vfork` | shares the address space; the parent sleeps until the child execs or exits |
| 59 | execve | `sc_execve` |  |
| 60 | exit | `sc_exit` | ends the calling thread; the group lives until its last thread is gone |
| 61 | wait4 | `sc_wait4` |  |
| 62 | kill | `sc_kill` |  |
| 63 | uname | `sc_uname` |  |
| 67 | shmdt | `sc_shmdt` |  |
| 72 | fcntl | `sc_fcntl` |  |
| 73 | flock | `sc_flock` | whole-file locks, deadlock free, released with the open file description |
| 74 | fsync | `sc_fsync` | writes the file's data and metadata to disk |
| 75 | fdatasync | `sc_fsync` | same as fsync |
| 76 | truncate | `sc_truncate` |  |
| 77 | ftruncate | `sc_ftruncate` | EINVAL on a non-regular descriptor or one open read-only |
| 79 | getcwd | `sc_getcwd` |  |
| 80 | chdir | `sc_chdir` |  |
| 81 | fchdir | `sc_fchdir` |  |
| 82 | rename | `sc_rename` |  |
| 83 | mkdir | `sc_mkdir` |  |
| 84 | rmdir | `sc_rmdir` |  |
| 85 | creat | `sc_creat` |  |
| 86 | link | `sc_link` | tmpfs and ext2; EPERM on FAT |
| 87 | unlink | `sc_unlink` |  |
| 88 | symlink | `sc_symlink` | tmpfs and ext2; EPERM on FAT |
| 89 | readlink | `sc_readlink` | EINVAL for anything but a symbolic link |
| 90 | chmod | `sc_chmod` | permission bits on tmpfs and ext2; FAT keeps 0644/0755 by the read-only attribute |
| 91 | fchmod | `sc_fchmod` |  |
| 92 | chown | `sc_chown` | tmpfs only (EPERM on FAT) |
| 93 | fchown | `sc_fchown` |  |
| 94 | lchown | `sc_lchown` |  |
| 95 | umask | `sc_umask` | applied at create time by every creating call |
| 96 | gettimeofday | `sc_gettimeofday` | served by the vDSO without a system call |
| 97 | getrlimit | `sc_getrlimit` |  |
| 98 | getrusage | `sc_getrusage` | `ru_utime` only (all CPU time counts as user time); children read zero |
| 99 | sysinfo | `sc_sysinfo` | uptime, memory, process count |
| 102 | getuid | `sc_zero` |  |
| 103 | syslog | `sc_syslog` |  |
| 104 | getgid | `sc_zero` |  |
| 107 | geteuid | `sc_zero` |  |
| 108 | getegid | `sc_zero` |  |
| 109 | setpgid | `sc_setpgid` |  |
| 110 | getppid | `sc_getppid` |  |
| 111 | getpgrp | `sc_getpgrp` |  |
| 112 | setsid | `sc_setsid` |  |
| 115 | getgroups | `sc_getgroups` | sorted, as `setgroups` stored them |
| 116 | setgroups | `sc_setgroups` | `CAP_SETGID`; at most 65536 |
| 121 | getpgid | `sc_getpgid` |  |
| 124 | getsid | `sc_getsid` |  |
| 125 | capget | `sc_capget` | versions 1 to 3 |
| 126 | capset | `sc_capset` | own thread only |
| 127 | rt_sigpending | `sc_rt_sigpending` |  |
| 128 | rt_sigtimedwait | `sc_rt_sigtimedwait` | `siginfo` carries the signal number only |
| 130 | rt_sigsuspend | `sc_rt_sigsuspend` |  |
| 131 | sigaltstack | `sc_sigaltstack` | SA_ONSTACK handlers run on it |
| 132 | utime | `sc_utime` |  |
| 133 | mknod | `sc_mknod` | FIFOs, sockets, regular files; character and block nodes need root |
| 137 | statfs | `sc_statfs` |  |
| 138 | fstatfs | `sc_fstatfs` |  |
| 140 | getpriority | `sc_getpriority` | `PRIO_PROCESS` only; returns 20 - nice like Linux |
| 141 | setpriority | `sc_setpriority` | `PRIO_PROCESS` only |
| 142 | sched_setparam | `sc_sched_setparam` | priority 0 only |
| 143 | sched_getparam | `sc_sched_getparam` |  |
| 144 | sched_setscheduler | `sc_sched_setscheduler` | `SCHED_OTHER`, `SCHED_BATCH`, `SCHED_IDLE` (no effect); real-time policies give `EPERM` |
| 145 | sched_getscheduler | `sc_sched_getscheduler` | always `SCHED_OTHER` |
| 146 | sched_get_priority_max | `sc_sched_get_priority_max` |  |
| 147 | sched_get_priority_min | `sc_sched_get_priority_min` |  |
| 148 | sched_rr_get_interval | `sc_sched_rr_get_interval` | 0 |
| 149 | mlock | `sc_mlock` | accepted, no effect (no swap) |
| 150 | munlock | `sc_munlock` |  |
| 151 | mlockall | `sc_mlockall` |  |
| 152 | munlockall | `sc_munlockall` |  |
| 157 | prctl | `sc_prctl` | `PR_SET/GET_PDEATHSIG`, `SET/GET_NAME`, `SET/GET_NO_NEW_PRIVS`, `SET/GET_DUMPABLE`, timer slack, child subreaper (accepted), `CAPBSET_READ/DROP`, `SET/GET_KEEPCAPS`, `GET_SECUREBITS`, `CAP_AMBIENT`; others `EINVAL` |
| 158 | arch_prctl | `sc_arch_prctl` | ARCH_SET_FS/GET_FS/SET_GS/GET_GS |
| 160 | setrlimit | `sc_setrlimit` | CPU, AS, NPROC, NOFILE, FSIZE, STACK and NICE enforced (see below) |
| 162 | sync | `sc_sync` |  |
| 165 | mount | `sc_mount` | types `fat` (device `hdb`..`hdd` or `/dev/hdX`) and `procfs` |
| 166 | umount2 | `sc_umount2` |  |
| 169 | reboot | `sc_reboot` |  |
| 186 | gettid | `sc_gettid` | the thread id; `getpid` returns the thread group id |
| 200 | tkill | `sc_tkill` | signal to one thread |
| 201 | time | `sc_time` | served by the vDSO without a system call |
| 202 | futex | `do_futex` | `WAIT`, `WAKE`, `WAIT_BITSET`, `WAKE_BITSET`, `REQUEUE`, `CMP_REQUEUE`, `WAKE_OP`, `PRIVATE`, `CLOCK_REALTIME`; other operations `ENOSYS` |
| 203 | sched_setaffinity | `sc_sched_setaffinity` | accepted when the mask contains CPU 0; the mask is not enforced |
| 204 | sched_getaffinity | `sc_sched_getaffinity` | returns 8 bytes: one bit per CPU that runs tasks (CPU 0 only unless `coal.smp=N`) |
| 213 | epoll_create | `sc_epoll_create` |  |
| 217 | getdents64 | `sc_getdents64` |  |
| 218 | set_tid_address | `sc_set_tid_address` | per thread |
| 228 | clock_gettime | `sc_clock_gettime` | vDSO for `CLOCK_REALTIME` and `CLOCK_MONOTONIC`; `MONOTONIC_RAW`, `BOOTTIME` and the coarse clocks read the same sources, process and thread CPU-time clocks from the scheduler |
| 229 | clock_getres | `sc_clock_getres` | 1 ns, 1 ms for the coarse clocks |
| 231 | exit_group | `sc_exit_group` | kills every thread of the group |
| 232 | epoll_wait | `sc_epoll_wait` |  |
| 233 | epoll_ctl | `sc_epoll_ctl` | see Events below |
| 234 | tgkill | `sc_tgkill` |  |
| 235 | utimes | `sc_utimes` |  |
| 257 | openat | `sc_openat` |  |
| 258 | mkdirat | `sc_mkdirat` |  |
| 259 | mknodat | `sc_mknodat` |  |
| 260 | fchownat | `sc_fchownat` |  |
| 261 | futimesat | `sc_futimesat` |  |
| 262 | newfstatat | `sc_newfstatat` | AT_FDCWD and absolute paths |
| 263 | unlinkat | `sc_unlinkat` | AT_REMOVEDIR |
| 264 | renameat | `sc_renameat` |  |
| 265 | linkat | `sc_linkat` | tmpfs only; AT_EMPTY_PATH links the descriptor's file (root only, else ENOENT) |
| 266 | symlinkat | `sc_symlinkat` | tmpfs only |
| 267 | readlinkat | `sc_readlinkat` | an empty path reads an O_PATH symlink descriptor |
| 268 | fchmodat | `sc_fchmodat` |  |
| 269 | faccessat | `sc_faccessat` |  |
| 270 | pselect6 | `sc_pselect6` | temporary signal mask, timespec timeout |
| 271 | ppoll | `sc_ppoll` | temporary signal mask, timespec timeout |
| 273 | set_robust_list | `sc_set_robust_list` | walked at thread exit: owner-died is set and one waiter woken |
| 274 | get_robust_list | `sc_get_robust_list` |  |
| 280 | utimensat | `sc_utimensat` | UTIME_NOW and UTIME_OMIT |
| 281 | epoll_pwait | `sc_epoll_pwait` |  |
| 282 | signalfd | `sc_signalfd` |  |
| 283 | timerfd_create | `sc_timerfd_create` | `CLOCK_REALTIME`, `CLOCK_MONOTONIC`, `CLOCK_BOOTTIME` |
| 284 | eventfd | `sc_eventfd` |  |
| 285 | fallocate | `sc_fallocate` | mode 0, KEEP_SIZE, PUNCH_HOLE (with KEEP_SIZE) and ZERO_RANGE on tmpfs; EOPNOTSUPP otherwise |
| 286 | timerfd_settime | `sc_timerfd_settime` | millisecond resolution |
| 287 | timerfd_gettime | `sc_timerfd_gettime` |  |
| 288 | accept4 | `sc_accept4` |  |
| 289 | signalfd4 | `sc_signalfd4` |  |
| 290 | eventfd2 | `sc_eventfd2` |  |
| 291 | epoll_create1 | `sc_epoll_create1` |  |
| 293 | pipe2 | `sc_pipe2` |  |
| 295 | preadv | `sc_preadv` |  |
| 296 | pwritev | `sc_pwritev` |  |
| 299 | recvmmsg | `sc_recvmmsg` | the timeout is looked at after each message, as on Linux |
| 302 | prlimit64 | `sc_prlimit64` | any process; 64-bit values |
| 306 | syncfs | `sc_syncfs` |  |
| 307 | sendmmsg | `sc_sendmmsg` |  |
| 316 | renameat2 | `sc_renameat2` | RENAME_NOREPLACE and RENAME_EXCHANGE on tmpfs |
| 318 | getrandom | `sc_getrandom` | RDRAND, else a TSC-seeded generator |
| 326 | copy_file_range | `sc_copy_file_range` | in-kernel copy, same or different file systems |
| 327 | preadv2 | `sc_preadv2` | flags accepted, RWF_NOWAIT ignored |
| 328 | pwritev2 | `sc_pwritev2` | flags accepted |
| 332 | statx | `sc_statx` | basic stats mask |
| 435 | clone3 | `sc_clone3` | no `set_tid` or `cgroup`; `pidfd` is ignored as on Linux without `CLONE_PIDFD` |
| 436 | close_range | `sc_close_range` | CLOSE_RANGE_UNSHARE, CLOSE_RANGE_CLOEXEC |
| 439 | faccessat2 | `sc_faccessat2` | AT_EACCESS, AT_SYMLINK_NOFOLLOW |
| 441 | epoll_pwait2 | `sc_epoll_pwait2` |  |
| 452 | fchmodat2 | `sc_fchmodat2` | AT_SYMLINK_NOFOLLOW |

Behaviour worth knowing:

- Resource limits: `RLIMIT_CPU` (SIGXCPU at the soft limit, repeated every second, SIGKILL at the
  hard limit; counted per process in timer ticks, children start at zero), `RLIMIT_AS` (`mmap` and
  `brk` fail with `ENOMEM`; the stack is not counted) and `RLIMIT_NPROC` (`fork` fails with `EAGAIN`;
  the limit applies to every process in the system), `RLIMIT_STACK` (up to 8 MiB) and `RLIMIT_NICE`. `MEMLOCK`, `LOCKS`,
  `SIGPENDING`, `MSGQUEUE`, `RTPRIO`, `RTTIME` and `CORE` are kept without an effect, as Coal has nothing they could limit.
  `DATA` and `RSS` are not enforced: they read as unlimited, and setting them to anything else is `EINVAL`. A hard limit cannot be
  raised (`EPERM`), not by root either: `CAP_SYS_RESOURCE` is not among root's capabilities. Limits
  that stopped a process are listed in `RlimitHits` of `/proc/<pid>/status` and are merged into the
  parent when the process exits, so the parent can read them from the zombie before it reaps it.
- A process whose parent exits sends it `SIGCHLD` (ignored by default). A parent with a handler
  therefore wakes from `poll` with `EINTR` when a child dies.
  the item at the next scan. An epoll set in an epoll set works up to four levels deep; deeper, or in a loop, is `ELOOP`.
- Signals: handlers, `sa_mask`, `SA_RESETHAND`, `SA_NODEFER`, `SA_RESTORER` and
  `SA_RESTART` work; delivery happens on return from system calls and interrupts.
  `SIGSTOP`/`SIGTSTP` have no effect (no job control stop).
- `SA_RESTART`: `read`, `write`, `readv`, `writev`, `wait4`/`waitpid`, `accept4`, `sendto`,
  `sendmsg`, `sendmmsg`, `recvfrom`, `recvmsg` and `recvmmsg` interrupted by such a handler are re-executed after
  `sigreturn`; `poll`, `select`, `pselect6`, `nanosleep` and `connect` always
  return `EINTR`, as on Linux. Sockets with `SO_RCVTIMEO` restart with the full timeout.
- The x87 and SSE state is per process (lazy switching); a signal frame carries it in
  `sigcontext.fpstate`.
- `execve` runs `#!interpreter [arg]` scripts (the rest of the line is one argument, at most four
  levels, `ELOOP` beyond); other formats give `ENOEXEC`.
- Pipes hold 64 KiB; writes of up to `PIPE_BUF` (4096) bytes are atomic.
- `AF_UNIX` (`kernel/net/unix.c`): `SOCK_STREAM`, `SOCK_DGRAM` and `SOCK_SEQPACKET`, pathname and abstract
  names (and autobind), `listen`/`accept`, `socketpair`, `SCM_RIGHTS`, `SCM_CREDENTIALS`, `SO_PASSCRED`,
  `SO_PEERCRED`, `SO_RCVBUF`/`SO_SNDBUF`, `MSG_PEEK`, `MSG_DONTWAIT`, `MSG_TRUNC`, `MSG_CTRUNC`, `MSG_NOSIGNAL`,
  `shutdown`. A datagram larger than the send buffer gives `EMSGSIZE`. A pathname socket is an `S_IFSOCK` inode on a tmpfs (or
  an unlinkable name), so `bind` on an existing name gives `EADDRINUSE` and `connect` to a non-socket `ECONNREFUSED`.
  Descriptors in flight count as references, so a socket that is only in flight stays alive; a cycle of
  sockets carried by each other is freed when a descriptor closes.
- `rmdir` and `rename` over an open directory follow Linux: the open descriptor then sees an
  empty directory with `st_nlink` 0.
- `select` and `pselect6` accept descriptors below 1024 (`EINVAL` above, as on Linux) and report only read,
  write and error readiness like `poll`.
- `statfs`/`fstatfs` report cluster counts for FAT, block counts for ext2 and tmpfs and a type for devfs/procfs.
  FAT cannot hold links, symbolic links, owners or arbitrary modes: `link` and `symlink` return `EPERM` there.
- The file system is a dentry/inode VFS (`kernel/fs/vfs`). `/tmp`, `/run` and `/dev/shm` are tmpfs (limit
  `size=`, default half of physical memory; `ENOSPC` beyond), `/` is ext2 (FAT16 with `rootfstype=fat`). Path resolution is iterative with at most
  40 symbolic links (`ELOOP`), honours trailing slashes (`ENOTDIR`) and `O_NOFOLLOW`, `O_DIRECTORY`, `O_PATH`,
  `AT_SYMLINK_NOFOLLOW`, `AT_EMPTY_PATH` and `AT_FDCWD`. Permission checks use the owner, group and mode of the inode, the
  sticky bit and `S_ISGID` directories, supplementary groups included; `CAP_DAC_OVERRIDE` and its relatives bypass them. `getdents64` returns `d_type`.
- `RLIMIT_NOFILE` bounds the descriptor table (it grows on demand, `EMFILE`); `RLIMIT_FSIZE` limits the size a
  write, `truncate` or `fallocate` can produce (`SIGXFSZ`, then `EFBIG`).
- `fcntl` locks: `flock`, POSIX record locks (`F_SETLK`, `F_SETLKW`, `F_GETLK`; released when the process closes
  any descriptor of the file) and open-file-description locks (`F_OFD_*`). Blocking requests detect deadlock
  (`EDEADLK`).
- Networking: `127.0.0.0/8` and the own address are looped back without a NIC (interface `lo`,
  32-packet queue, UDP overflow is dropped); a connected UDP socket sees `ECONNREFUSED` once
  after an ICMP port unreachable. With `IP_RECVERR` an unconnected one does too, unreachable nets and hosts are errors as well, and
  `recvmsg(MSG_ERRQUEUE)` gives the datagram, its destination and the ICMP error (`struct sock_extended_err`), at most 16 waiting.
- Credentials (`kernel/process/cred.c`): real, effective and saved ids, supplementary groups and the five capability sets belong to a
  thread and follow capabilities(7) through `set*id`, fork and `execve`. There are no file capabilities, setuid programs or namespaces.
- `/proc/self/exe` and `/proc/<pid>/exe` are links to the program for `readlink`, `stat`, `open`, `access` and `execve`.
- `poll` asks each driver (tty, pipe, serial) for readiness and sleeps until an
  event or the timeout. Regular files are always ready.
- `mmap` maps anonymous memory and regular files (shared and private, through the per-inode page cache described in ARCHITECTURE.md; `MAP_FIXED` included); `brk` grows the heap. `mprotect`
  changes protections page-exactly, `PROT_NONE` pages fault, copy-on-write pages stay read-only until written.
- The kernel has no restorer of its own (the vDSO has none either): `rt_sigaction` accepts a handler without
  `SA_RESTORER` like Linux, but delivering that signal ends the process with `SIGSEGV`. libc supplies one.
  A signal that is blocked or being waited for in `rt_sigtimedwait` is queued even when ignored.
  An instruction fetch from a non-executable mapping raises `SIGSEGV`. A signal frame skips the 128-byte
  red zone and honours `sigaltstack`.
- `utime` stores the modification time on FAT.
- `syslog` reads the 16 KiB kernel log ring (`dmesg`).
- `arch_prctl` keeps the FS and GS bases per process; they are saved on switch and reset by `execve`.
