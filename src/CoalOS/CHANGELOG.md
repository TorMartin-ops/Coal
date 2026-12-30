# Changelog

## Unreleased

December 2026, newest first:

- `tools/release/make_release.py` packs a build into one archive that runs without a compiler (`coal`, `coal-mcp`, images, license texts). Its receipts are byte for byte those of the build.
- Verdicts were checked between two machines with different Intel CPUs and QEMU 6.2.0 and 8.2.2: the same bits in all 26 checks (`docs/agent-vm/verdict.md`).
- The same sources give the same user programs, disk image and loaded kernel in any build directory: paths in macros start at the source tree. The Python test
  image no longer holds caches with the time of its unpacking.
- Verdicts: `tools/coal verdict` (MCP: `coal_verdict`) runs a test command on a source tree in a fresh guest and writes a receipt of 1 to 2 KB;
  `coal verify` (`coal_verify`) computes it again from the checker's own files and names what differs; `coal why` (`coal_why_flipped`)
  finds a minimal set of changes that gives the same failure, or the seed, start time or variable that flips the verdict. No recording and no KVM. The guest can be a Linux
  kernel and image of your own (`docs/agent-vm/verdict.md`).
- README: "Why Coal" no longer calls exact replay on a kernel of its own unusual. It comes from QEMU, and Picobox does it on KVM.
- Recorder: the replay of a branch (`coal_session_fork`) no longer stops for good at its first instruction. The snapshot held a timer of QEMU's that could fire
  before the guest ran; it is taken out. Snapshots made before keep it: fork again (`docs/agent-vm/replay.md`).
- Kernel panic (use after free) when two threads let go of the last mappings of deleted files or removed shared memory segments at the same moment,
  or one wrote to such a file while another unmapped it. No privilege was needed, and one CPU was enough (`threads/cache_unlinked_*`).
- `shmdt` could unmap the attachment that another thread had just got at the same address (`threads/shm_detach_*`).
- `no_new_privs` holds for capabilities: `execve` gave root back the ones it had dropped (`difftest/corpus`, program `caps`).
- TCP: closing a listener with more than 32 connections in its queue resets all of them. The clients beyond the 32nd were never told and waited for
  ever (`difftest/corpus`, program `sockq`).
- Extended attributes: `trusted.*` asks for `CAP_SYS_ADMIN` instead of uid 0, and writing `security.*`, which anybody could do on any file, asks for it too
  (`CAP_SETFCAP` for `security.capability`; `difftest/corpus`, program `xattr`).
- `listen(N)` holds N + 1 connections and `listen(-1)` as many as there can be, as on Linux; it was N and 1. An `AF_VSOCK` listener with a backlog above 32
  accepted nobody.
- `read` of 0 bytes on a socket returns 0 at once. It waited for data, and took a waiting datagram.
- Smaller differences from Linux: a pending error of a UDP socket is reported before the datagrams that wait, and `recvmmsg` keeps an error met after the first
  message for the next call; `sendto` to port 0 is `EINVAL`, and nothing is delivered to a socket without a port; a `sendmsg` name of length 0 is no
  name; `shmget` of an impossible size is `EINVAL`; a removed segment is freed when its last attachment is mapped over. `sh` takes `-` as the end of
  its options and `+e`, `+x`.
- `env` of `coal_run` and `coal_spawn` takes 512 entries of any length. Beyond 16 entries, or 2 KiB in all, entries were dropped without a word; what does
  not fit is now refused. With an older disk image, whose agentd still drops them, the gateway refuses.
- TCP: 300 connections at once instead of about 31 over loopback, for the whole machine. The tables grow (at most 8192), a connection gets its
  buffers with its first data and gives them back in `TIME_WAIT`, segments find their connection by hash, and `listen` takes a backlog of up to
  4096 (`difftest/corpus`, program `manysock`).
- System V shared memory (`shmget`, `shmat`, `shmdt`, `shmctl`), with the attach count through fork, execve and exit. PostgreSQL 16 runs
  (`distro/postgres`).
- `SIOCGIFCONF`, `SIOCGIFINDEX` and `SIOCGIFNAME` on any socket; `/proc/stat` in Linux's format with the busy and idle time of each CPU.
- Capabilities (`capget`, `capset`, `prctl`), supplementary groups (`getgroups`, `setgroups`) and the resource limits that PAM sets. They decide: every privileged operation asks for
  its capability, no longer for uid 0. `su`, `runuser` and `setpriv` work (`distro/privs`). `execve` now sets the saved ids to the effective
  ones, as Linux does: a program run after `setresuid(1000, 1000, 0)` could take uid 0 back. `/proc/self/exe` can be opened and executed.
- Host names work for Ubuntu's programs (glibc): `IP_RECVERR` with its error queue, `sendmmsg` and `recvmmsg` (`distro/dns`). A datagram made of
  several buffers is sent and received whole; only the first buffer was. A connected UDP socket no longer hears strangers.
- `sh -c -- COMMAND` works. glibc 2.38 and later run `system()` and `popen()` that way, so in Ubuntu's programs every one of them failed
  (`guest/sh_test`).
- Gateway: a tool call with an argument the tool does not have is refused with the closest accepted name. It was ignored: `coal_run` with
  `timeout` or `working_dir` ran with the defaults and reported success. A client that sends stray arguments must drop them.
- Gateway: the structured result of `coal_job_output` has the output (`text`) and that of `coal_context_diff` the diff (`diff`). A client that shows
  only the structured part had the model approve a diff it had not seen.
- Gateway: `coal_write_file` and `coal_download` without `mode` keep the permissions of the file they replace. A script lost its executable bit. Setuid,
  setgid and sticky are dropped, and a symbolic link is replaced by a file with 0644; the result says so in both cases.
- Gateway: a VM booted, restored or forked by a call that ran as an MCP task, or over HTTP, was killed when that call was over (the parent-death
  signal goes by thread). One thread that lives as long as the gateway now starts every VM.
- Gateway: a `coal_fork` that fails (no room in `/dev/shm`, a copy that cannot be started) leaves the VM running and removes its files. The VM stayed
  paused for good. `coal_branch_abort` removes the saved device state as well.
- Gateway: `workspace_id` reaches the copies of a copy, as `docs/agent-vm/fork.md` says; before, only the Python API did. Using one counts as use of the
  outer branch.
- Gateway: `coal_branch_abort` or `coal_branch_commit` while a fork was going on inside a copy left QEMU processes that no `workspace_id` reached. It now
  waits for that fork and ends its copies as well.
- `coal_guide`: the network section says that only loopback works without a network card, which the default VM lacks, and `coal_screen` is
  named with the `screen=true` it needs.
- Gateway: after `coal_restore` the messages about a context mount say to mount under another name. "Mount again" failed, because the guest comes back with
  the mounts of the snapshot.
- Gateway: an apply in the parent while `coal_fork` was loading a copy. The copy showed the parent's change backwards in its diff, and applying that
  put the old text back on the host.
- Gateway: two copies of a VM that ran `coal_context_apply` at the same moment. One could fail after it had written host files, with no audit record
  and a next diff against the old text. Applies now run one at a time, and an error of the host is recorded with what was written before it.
- Gateway: `coal_branch_commit` of a copy that was itself paused (`coal_fork pause_parent=true` in it) left the VM paused for good. It now goes on.
- Gateway: `coal_fork` and `coal_snapshot` during a file transfer. The copy could begin with half a request in agentd, and the fork then failed after 60 s
  ("agentd did not answer").
- Gateway: the handle of a background job is `j4f2a9c07-3` instead of `j1-3`, with a random part for each boot, copy and restore, and names that job
  or none. Jobs started in two copies, or before and after a restore or a new boot, had the same handle, and `coal_job_signal` could kill the wrong one.
- Gateway: the handle of a background job holds in the copies of a VM, after `coal_branch_commit` and after `coal_restore` of a whole-VM
  snapshot; it was refused as one "of an earlier boot" although the job ran on.
- Context mounts follow `coal_fork` and `coal_branch_commit`: mount, fork, edit in a copy, diff and apply works (`docs/agent-vm/context.md`). Before, nobody
  answered when a copy opened a file that had not been fetched. agentd has a new request, `ctx.resend`.
- `coal_guide` describes the kernel as it is: it denied threads, links, `chown`, loopback, git and python and gave 32 descriptors per process. A
  unit test compares its system calls, applets, devices and limits with the sources.
- Gateway: a VM is a QEMU `microvm` unless something it needs is only on `pc` or this QEMU has no `microvm`; before, `pc` was the default. Under KVM a
  sandbox starts in 121 ms instead of 178 and takes 33 MiB instead of 61. **`coal_screen` and `coal_keys` now need `coal_boot screen=true`**, and
  without `COAL_NET=open` the guest has no network card. `COAL_MACHINE=pc` gives the old machine. VM snapshots come back on the machine they were
  made on (`docs/agent-vm/gateway.md`).
- `tar -xzf` and `tar -tzf` (coalbox) no longer fail at random after unpacking everything: tar stopped reading at the end of the archive and
  killed its own decompressor (SIGPIPE) if the last zeros of the padding were not yet written. It now reads
  them, and reports a child killed by a signal as that, not as "returned status 2".
- Test runs: a program that printed `@@COALTEST exit=0` itself was taken to have passed, in the test kit and in `coal_record_run`. The result line now
  carries a random key per run that only init gets. Bundles of single commands without a key are refused: record them again.
- The exit status in a replay comes from init by a way of its own (the kernel writes it to QEMU's debug console, for PID 1 only). Before, somebody who
  chose the key of a bundle could have the command print a result line that was believed. Bundles must be recorded again: the kernel is another one.
- A replay reports an edited manifest and names the field: commands, order, exit codes, output and guest options are compared with the replayed
  guest. Before, a changed `command` was printed as part of an "identical" replay. Failed requests are kept as steps. What it says of a mounted
  directory is counted again, or named as not checked.
- A recorded session that mounted a git repository and then wrote a file could not be ended ("disagree with the steps"), and neither could one that wrote
  `/etc/gitconfig` itself after any mount; a manifest with that write left out passed.
- Security: a newline in a guest path of `coal_record_run` or of a replay bundle ran commands of `debugfs` on the host, which can write host
  files. Such paths are refused, and a bundle's inputs are read only from its own directory.
- The secrets filter also withholds `.envrc`, the configuration of git submodules and worktrees, the credential files of `gh` and under `.claude`, `.m2/settings.xml`,
  `local.settings.json` and shell histories.
- Write-back leaves files in the guest whose names have control or text direction characters (they could forge lines of the diff) or that Windows
  file systems take for another name (`GIT~1`, `.git.`); `coal_context_diff` lists them.
- A replay bundle's input list can no longer name a file outside the bundle, and the inputs must be as recorded. A build directory with a space or
  a shell character in its path no longer breaks snapshots and forks.
- New replay bundles and the context cache are readable by their user only (mode 0700). Bundles from before keep their mode.
- QEMU gets a few named variables of the gateway's environment (`PATH`, `HOME`, `LANG`, `TMPDIR`, `LD_LIBRARY_PATH`, `QEMU_MODULE_DIR`), not
  the API keys an MCP client may have there, and leaves no core dump.
- Without virtio devices the ATA disk is opened as a raw image; QEMU guessed the format from bytes that the guest can write.
- Gateway: a message from the guest that cannot be handled ends the link with a reason; calls no longer wait for their timeout. The transfer and frame
  sizes agentd announces are kept within bounds.
- `coal_restore` refuses a snapshot whose command line has no `-nic` (QEMU then opened the network), whose disk image names another host file, that
  has a vsock device this gateway does not give, or that was taken without the present `COAL_QEMU_ARGS`.
- `coal_restore` no longer runs the command line stored in a VM snapshot: the program, the paths, the network mode and `COAL_QEMU_ARGS` are the
  gateway's own. A snapshot taken with `COAL_NET=open` came back with an open network in a restricted gateway. Existing snapshots work; one with
  arguments the gateway does not know is refused.
- A copy or a restored VM runs only when QEMU maps the saved memory copy-on-write, which the gateway now checks. The shim that asks for it did
  nothing when the path had a symbolic link in it or the loader could not load it, and VMs then wrote into each other's memory and the snapshot.
- Recorded runs and sessions start from `disk.pristine.img`, which the build now makes. In an ordinary build directory they used `disk.img` and so
  whatever an earlier VM had changed on it. A build directory from before needs one `coal_build`, which leaves `disk.img` alone.
- `coal_read_file` with `save_to` needs `COAL_HOST_ROOTS`: a directory that may only be mounted (`COAL_CONTEXT_ROOTS`) is no longer writable
  past the reviewed diff. It refuses `.git`, replaces an existing file only with `overwrite=true`, and the file appears when all bytes are there.
- Admission slots lie in a directory of the user (`/tmp/coal-testkit-UID/`, mode 0700) instead of the shared `/tmp/coal-testkit/slots/`, and a slot
  file that is a symbolic link is refused: another local user could have had a file of yours overwritten and made mode 0666. A checkout from before
  this and one from after do not queue for each other; `COAL_TESTKIT_SLOT_DIR` sets a common directory.
- A copy made with `coal_fork` no longer pays twice for memory its parent never used: a 100 MB file in a copy takes 97 MiB of host memory
  instead of 192 (`docs/agent-vm/memory.md`).
- Memory that a guest has freed goes back to the host (virtio-balloon free page reporting): 106 -> 6 MiB of guest RAM 5 s after a 100 MB file is
  deleted. Copies made with `coal_fork` give back only their own pages. `COAL_FREE_PAGES=0` turns it off (`docs/agent-vm/memory.md`).
- Recorder: a recording that starts from a snapshot and its replay are both held until the recorder starts them (`"start": "cont"` in the
  manifest): 62 of 62 replays were exact. Older bundles are tried both ways.
- `close_range` (`CLOSE_RANGE_UNSHARE`, `CLOSE_RANGE_CLOEXEC`). agentd closes a command's descriptors with it instead of about 1,020 calls:
  one command 2.16 -> 1.74 ms (TCG).
- Several CPUs per sandbox: `COAL_CPUS=N` in the gateway, off by default. Forks and snapshots keep the number; recording needs one CPU.
  Reads of cached file data run without the big kernel lock, and a boot CPU that waits for the lock halts. `debug/racecheck` checks the
  code that runs without the lock.
- Scheduler: a thread that ran alone no longer waits for a newcomer to catch up (902 -> 3.6 ms in `threads/sched_alone`; Linux 8 ms).
- Futex: the mark a dying owner leaves in a robust mutex goes into the page the process sees, also when a sibling forks at that moment.
- ext2: after a power cut a file replaced by a rename is the old or the new one, also when it has another hard link or both
  inodes share a disk block (`ext2/replace_host`). A rename that finds no memory fails instead of losing its order.
- ext2 and page cache: clean cache has no fixed limit and is given back under memory pressure; `/proc/cachestat` and `Cached`, `Buffers` and
  `MemAvailable` in `/proc/meminfo` show it. The flush thread writes in larger commands and takes over the writing from programs.
- `read`, `write`, `sendfile` and `copy_file_range` move 64 KiB at a time instead of 4.
- Agent protocol: `fs.write` and `fs.read` carry their data unencoded when both sides offer it; `fs.write` no longer syncs the file system.
  With the larger transfers, a 32 MiB upload costs the guest 121 M instructions instead of 1,656 M.
- Gateway: `COAL_MACHINE=microvm` and `COAL_GATEWAY_SHARED=1`. Ten idle sandboxes: 37.4 -> 23.8 MiB each with both (TCG, `docs/agent-vm/memory.md`).
- Bootable ISO and disk images for ordinary virtual machines, tested on QEMU with TCG and KVM (`docs/run-on-hypervisors.md`).
- Test kit: a guest command near its time limit is dumped while it still runs.

November 2026:

- ext2 root file system on virtio-blk (revision 1, 128/256 byte inodes, 1/2/4 KiB blocks, sparse_super, filetype,
  large_file), replacing FAT16 as the default root. Page-cache data path, linear directories, all Linux rename rules,
  links, symbolic links, special files, permissions, orphans, `statfs`, `fsync`/`syncfs` through the disk flush, a
  clean/not-clean mount state, and ordered metadata writes with delayed block reuse in place of a journal. FAT16 stays
  available with `rootfstype=fat`. The root image is built without root by `mke2fs -d` plus `debugfs`, is
  deterministic, has a size set by `COAL_ROOT_SIZE_MB`, and is checked by `e2fsck -fn`.
- Tests: every guest run uses a private disk copy and must leave a clean `e2fsck -fn` image; `ext2_test`; ATA, FAT and
  microvm smoke suites; a user-space harness with a differential fuzz against the host file system; a power-cut suite
  (QEMU `blklogwrites`, seeded cuts, `e2fsck -fn/-fy`, read-back of fsynced files in Coal); an ext2 variant of the
  difftest fuzzer; `ext2_full` (ENOSPC on blocks and inodes, 8 MiB image); `ext2/xcheck` (debugfs and mke2fs cross-checks).
- ext2 extended attributes (`user.`, `trusted.`, `security.`): one attribute block per inode in the standard layout, so
  `e2fsck` and `debugfs` read it; written after every change, freed with the inode. A value that does not fit the block
  gives `ENOSPC` and leaves the list as it was.
- Boot options `coal.flush=MS` (0 turns the flusher off) and `coal.ext2wd=SECONDS` (ext2 diagnostic watchdog).
- Security audit 2026-11 (`docs/security/audit-2026-11.md`): `accept` and `socketpair` reserve the descriptor before
  consuming the connection (use after free at `EMFILE`); `rt_sigreturn` validates selectors, RFLAGS, addresses and
  the MXCSR of the FXSAVE image, and a faulting `iretq` becomes a user fault; user GS and FS bases are read without a
  `swapgs` window and the paranoid entry stub tells kernel from user GS by range; `cmsg` lengths cannot wrap;
  `SCM_RIGHTS` chains are released with a work list and the collector no longer runs with interrupts off; virtio
  queues validate every used-ring id and length and fail a lying device; credentials are checked for `kill`,
  `tkill`, `setpriority`, `prlimit64`, `setpgid`, `setsid`, `reboot`, `syslog`, privileged ports and the `sched_*`
  calls; listeners match their bind address and martian packets are dropped; failed vsock connects free their
  ring; zero-length stream sends queue nothing; `getdents64` padding is zeroed; executable BSS is demand-zero and
  charged to `RLIMIT_AS`; sequence numbers, ports and the DHCP xid are random; tmpfs bounds `fallocate` and
  `size=0`; `waitpid(INT_MIN)`, absolute `clock_nanosleep` and pid exhaustion are handled; virtio PCI windows are
  checked against the BAR.
- Test kit: `guest/sec_test`, the `sec_nonroot` difftest program and fuzzer seeds for forged signal frames, control
  messages and `arch_prctl`. A guest upload that fails now stops the run with the guest's wget status, the host
  server's request log and the guest network state; it is no longer retried.
- VFS rewrite: dentry/inode/mount/super_block model with an iterative path walk (40 symbolic links, trailing
  slashes, `..` across mounts), permission checks (owner, group, other, sticky, setgid directories, root
  bypass) and a legacy adapter that keeps FAT, devfs and procfs on their path-based drivers. New tmpfs on
  `/tmp`, `/run` (0755) and `/dev/shm` with hard links, symbolic links, FIFOs, sockets, device nodes, owners,
  times, holes, `size=` and `ENOSPC`; FAT stays the boot disk. The full `*at` family (`openat` flags `O_PATH`,
  `O_NOFOLLOW`, `O_DIRECTORY`; `mkdirat`, `mknodat`, `unlinkat`, `renameat`/`renameat2`, `linkat`, `symlinkat`,
  `readlinkat`, `fchmodat`/`fchmodat2`, `fchownat`, `faccessat`/`faccessat2`, `utimensat`, `statx`), plus
  `chmod`, `chown`, `umask`, `truncate`, `fchdir`, `mknod`, `utimes`, `fallocate`, `sendfile`, `copy_file_range`,
  `preadv`/`pwritev` (and the `2` variants), `syncfs`. `getdents64` reports `d_type`.
- File descriptors: the table is reference counted and grows on demand, bounded by `RLIMIT_NOFILE` (`EMFILE`);
  `RLIMIT_FSIZE` raises `SIGXFSZ` then `EFBIG`. `flock`, POSIX record locks and open-file-description locks
  with deadlock detection.
- AF_UNIX: stream, dgram and seqpacket sockets with pathname and abstract names, `socketpair`, `SCM_RIGHTS`,
  `SCM_CREDENTIALS`, `SO_PASSCRED`, `SO_PEERCRED`, `MSG_PEEK`/`MSG_TRUNC`/`MSG_CTRUNC`, `EMSGSIZE`, and
  `poll` support. `socketpair` is no longer a pair of pipes. Sockets that only carry each other in flight
  are collected when a descriptor closes. `linkat` accepts `AT_EMPTY_PATH`.
- Test kit: `/tmp` is tmpfs, so the conformance, difftest and fuzz suites stage their files under `/conf`,
  `/dt` and `/fz`. New corpus programs `vfsat`, `locks`, `perm` and `usock2`; the conformance cases
  `files/symlink`, `files/hard_link` and `files/chmod_exec_bit` pass.
- Threads: `clone` and `clone3` with the pthread flag set, thread groups (`getpid` is the group id,
  `gettid` the thread id), per-thread signal masks and pending sets with process-wide pending signals,
  `tkill`/`tgkill`, `exit` versus `exit_group`, `execve` from a thread, `wait4` on groups,
  `/proc/<pid>/task`, `set_tid_address`, `set_robust_list`/`get_robust_list` with owner-died handling at
  thread exit, `CLONE_CHILD_CLEARTID` wake-ups, `CLONE_VFORK`, `sched_getaffinity`/`sched_setaffinity` for the
  single CPU, `rseq` answers `ENOSYS`. Descriptor table, handlers and cwd are shared by reference count.
- `MAP_GROWSDOWN` mappings grow on fault like the stack, keeping a 1 MiB gap to the mapping below; `RLIMIT_CORE` is stored.
- `futex` (`WAIT`, `WAKE`, `WAIT_BITSET`, `WAKE_BITSET`, `REQUEUE`, `CMP_REQUEUE`, `WAKE_OP`, private and
  shared, absolute and relative timeouts).
- `epoll` (`epoll_create`, `epoll_create1`, `epoll_ctl`, `epoll_wait`, `epoll_pwait`, `epoll_pwait2`), `eventfd`,
  `timerfd`, `signalfd`, `ppoll`, `pause`, `rt_sigsuspend`, `rt_sigpending`, `rt_sigtimedwait`.
- `prctl`, `sched_*` parameter calls, `getrusage`, `alarm`, `setitimer`/`getitimer`, `mremap`, `msync`, the
  `mlock` family, `MADV_DONTNEED` that zeroes private pages, and the clocks `CLOCK_MONOTONIC_RAW`,
  `CLOCK_BOOTTIME`, the coarse clocks and the process and thread CPU-time clocks.
- Tests: `threads` suite (static musl and glibc programs: pthreads, raw clone and thread-group semantics,
  epoll and the small calls).
- Port to x86_64, replacing the i386 kernel. Boot: Multiboot2 (GRUB) and Xen PVH (`qemu-system-x86_64 -kernel`)
  share one 32 to 64 bit trampoline. Kernel at -2 GiB, 4-level paging with a direct map of physical memory
  (no highmem), NX on data, SMEP/SMAP with `stac`/`clac` in the user copy routines, per-CPU data in GS,
  IST stacks for `#DF`, NMI and `#MC`, lazy FPU/SSE with FXSAVE64. ABI: SYSCALL/SYSRET with Linux x86_64
  numbers, registers and structures (`stat`, `dirent64`, `rt_sigframe` with `ucontext`, `timespec`,
  `iovec`, `msghdr`, `sockaddr`, `rlimit`, `sysinfo`), direct socket calls, `arch_prctl` and FSGSBASE,
  `mprotect`, `madvise`, `getrandom`, `sigaltstack`. A 64-bit vDSO (`clock_gettime`, `gettimeofday`, `time`,
  `getcpu`), an ELF64 loader for `ET_EXEC` and static PIE with the full auxiliary vector. ATA DMA and the
  e1000 use 64-bit clean addressing with buffers below 4 GiB. Removed: highmem and `kmap`, the `int 0x80`
  table, `sysenter`, `socketcall`, the i386 vDSO and all 32-bit structures. `rt_sigaction` now requires
  `SA_RESTORER`. coalbox `grep` understands bracket expressions.
- virtio (modern only): split virtqueues, PCI and MMIO transports, and drivers for block (`root=vda`),
  console (`/dev/hvc0`, kernel log with `console=hvc0`), rng and vsock (`AF_VSOCK` stream sockets with
  credit flow control). `docs/agent-vm/virtio.md`.
- Kernel: command line (`/proc/cmdline`) and a PVH entry for `qemu -kernel`; ChaCha20 random generator
  with `getrandom(2)`, `/dev/random` and `/dev/urandom`; DMA and MMIO helpers.
- agentd: link over vsock (`agentd.link=vsock`, port 1024), serial fallback. coal-gateway: `--virtio`
  and `vsock:`/`hvsock:` addresses.
- agentd replaces mcpd: length-prefixed JSON frames with multiplexed requests (a slow command no longer
  blocks a ping), a structured exec result (exit code, signal, duration, `killed_by`, per-stream byte
  counts), head and tail truncation with the full output kept in a file, non-interactive commands
  (stdin `/dev/null`, `CI=1 TERM=dumb`), background jobs with their own process groups and resource limits,
  atomic file writes, `fs.stat/mkdir/remove`. Wire protocol: `docs/agent-vm/protocol.md`.
- Kernel: `setrlimit`, `ugetrlimit` and `prlimit64` for CPU time, address space and process count
  (SIGXCPU then SIGKILL, ENOMEM, EAGAIN); the parent receives SIGCHLD when a child exits.
- coal-gateway: the MCP server core moved to `tools/coal-gateway`; adds Streamable HTTP with a bearer token,
  the tasks extension, job, `coal_stat`, `coal_mkdir` and `coal_remove` tools, `workspace_id` / `run_id` /
  `job_id` handles and a per-run JSONL call log. `tools/coal-mcp/server.py` stays the stdio entry point.
- mcpd: every command runs in its own session and is killed as a group on timeout; `coal_run`
  returns when the shell exits (background jobs no longer hold it); unlimited output is drained and
  flagged as truncated; errors carry errno text; numbers are range-checked instead of clamped.
- File transfer: large `coal_write_file` requests were corrupted because the guest's COM2 receive
  ring (2 KiB) drops bytes; writes now use small requests verified against mcpd's byte count, and
  `coal_read_file` with `save_to` fetches the whole file.
- sh: variables (`$?`, `$VAR`) are expanded when each command runs, so `false; echo $?` prints 1.
- coal-mcp: a bug inside a tool is a tool error, not "Method not found"; Python 3.9+ everywhere;
  the server version is read from `VERSION`; guide and docs describe 512 MiB defaults and the network.
- CI: read-only token permissions, `actions/checkout` pinned by commit SHA, concurrency group.

## 0.2.0 - 2026-11-17

Coal OS is now a Linux i386 ABI compatible system that boots to a shell.

- System calls: one table with Linux i386 numbers and struct layouts; about 70
  calls including fork/execve/wait4, pipes, signals with handlers, poll, mmap2,
  getdents64, stat64, nanosleep, syslog.
- Kernel: O(1) scheduler with wait queues, copy-on-write fork, VMA tree, demand
  paging, per-process state in the PCB (cwd, signals, TLS), signal delivery on
  return from interrupts, system calls run with interrupts enabled.
- File systems: VFS with FAT16/32 (long names, utime), devfs, procfs, pipes.
- User space: libc, `coalbox` multi-call binary, `sh`, `init`, `mcpd`.
- Logging: one `klog` path with a 16 KiB ring behind `dmesg`; debug levels compile out.
- Build: kernel `-O2 -Werror`, zero warnings; CI runs the build, the system call
  number check, the coal-mcp tests and a QEMU smoke test.
- coal-mcp: MCP server so Claude can build, boot and drive Coal OS, with a system
  guide, snapshot/restore/reset and file transfer.
- Removed dead code: the old shell and hello images, MSR/CPUID helpers, the
  init result framework, debug scaffolding, the pid-keyed side tables.

## 0.1.0 - 2025-01-30

First public version as a personal project: paging and allocators, ELF
loading, FAT16 with a VFS layer, drivers for keyboard, timer, serial and ATA
disk, a small shell. Boots with GRUB (Multiboot2).
