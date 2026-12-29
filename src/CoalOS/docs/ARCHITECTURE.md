# Architecture

Coal OS is a small monolithic kernel for x86_64 that runs Linux x86_64 binaries: static ELF64 (`ET_EXEC` and static PIE) and
dynamically linked programs, whose interpreter is mapped like the program. One CPU by default; SMP is experimental (see below).
About 32,000 lines of kernel C (40,000 with headers and assembly), including an IPv4 stack.

## Boot

1. Two loaders reach one entry in `boot/boot.asm`, which runs in 32-bit protected mode: GRUB with
   Multiboot2 (`boot/grub.cfg`, magic in EAX, information in EBX) and a hypervisor that boots
   an ELF directly with the Xen PVH note (`qemu-system-x86_64 -kernel kernel.bin`, `hvm_start_info`
   in EBX). The trampoline checks for long mode and NX, builds boot page tables (identity and
   direct map of the low 4 GiB with 2 MiB pages, kernel image at -2 GiB), enables PAE, EFER.LME and
   NXE, and jumps to 64-bit code at `kernel_entry`, which calls `main(magic, info)`.
   The image is linked by `src/arch/x86_64/linker.ld`: the trampoline at its physical address,
   the rest at `0xFFFFFFFF80000000` (`-mcmodel=kernel`).
2. `kernel_main_init()` (`kernel/core/init.c`) runs straight through: serial ports,
   VGA terminal, CPU setup (GDT, TSS with IST stacks, per-CPU data in GS, SMEP, SMAP, FSGSBASE, SYSCALL
   MSRs), the memory map (`boot_info.c` parses the Multiboot2 map or the PVH map; the kernel image and
   the information structure are carved out), memory, IDT, timers (TSC clock, local APIC or PIT clock
   event), the vDSO, FPU, scheduler, keyboard, file systems, then creates
   `/sbin/init`, enables interrupts and starts the scheduler. A failure before that point panics.
3. `/sbin/init` (PID 1, `userspace/init`) starts `/bin/sh` on the console and
   `/sbin/agentd` (the host agent) and restarts them when they exit.

## Memory

- Four-level paging. The layout is documented in `include/kernel/memory/paging.h`: user space is
  below 2^47 (`0x10000..0x7FFFFFFFF000`), all physical memory is mapped at `0xFFFF800000000000` with
  2 MiB pages and no execute, kernel stacks (guard page plus stack per task) start at
  `0xFFFFC00000000000`, the kernel image is at `0xFFFFFFFF80000000` (text read-only and executable, data
  not executable), device registers are mapped uncached by `ioremap()`. All kernel PML4 entries exist from
  boot, so a new address space copies them and stays in sync. There is no highmem and no temporary
  mapping: every frame is reachable through the direct map.
- Static executables link at `0x400000` (`user.ld`), static PIE loads at `0x555555554000`, the stack
  (8 MiB limit) ends at `0x7FFFFFFFD000`, below it the vvar page and the vDSO; `mmap` allocates
  downwards from `0x7F0000000000`. Data pages are never executable.
- The buddy allocator has two zones: below 4 GiB (DMA-capable, used for descriptor rings and
  PRD tables) and above. Frame allocator with reference counts (`frame.c`), buddy allocator
  (`buddy.c`), slab caches for 16 B - 1 KiB objects (`slab.c`), `kmalloc` on top.
- Per-process `mm_struct` with a red-black tree of VMAs (`mm.c`), demand-paged
  anonymous memory, copy-on-write fork, `brk`, anonymous `mmap`, `mprotect` (splits VMAs;
  `PROT_NONE` is a present page without the user bit) and `madvise` (`MADV_DONTNEED` and `MADV_FREE` act on private anonymous pages, other advice is ignored).
- File mappings (`mapcache.c`, VMAs with `VM_FILEMAP`): every regular file that is mapped or executed has a per-inode
  cache of page frames (`struct pcache` hanging off the inode, an rb tree of `cpage`). A fault fills a missing page through
  the file system's ordinary `read` driver op, so tmpfs, FAT and ext2 are all served by the same code. The fault handler
  drops `mm->lock` for the fill and re-checks the VMA afterwards (optimistic: a fill that lost a race is put back), which
  replaces a sleeping mmap rwsem without a lock that every page fault and every `mmap` must take. A PTE owns one frame
  reference. `MAP_SHARED` maps the cache frame itself, so all mappings and processes share one page; the first write
  makes the PTE writable and marks the page dirty. `MAP_PRIVATE` maps the frame read-only with `PAGE_COW` and copies on the
  first write. Dirty pages go back through a write-only open of the file on `msync`/`munmap`, `sync`, unmount, the flusher,
  and before any `read`/`pread`/`ftruncate` of the file; a page is marked clean only when no page table maps it any more
  (frame count 1). The cache's open files hold the inode, and with it the cache; they are closed by whoever takes them out
  under `g_pc_lock` while nothing uses the cache (`nmaps`), so that nobody finds a cache that another task is freeing.
  `read`/`write` and `ftruncate` keep the cache coherent (`mc_before_io`, `mc_after_write`,
  `mc_truncate`). A page wholly past the end of the file is `SIGBUS` on a fault. Known limit: truncating a file does not
  yet remove pages that are already mapped beyond the new end (they stay readable until unmapped; new faults get
  `SIGBUS`). `exec` maps `PT_LOAD` segments of the program and its interpreter from the cache (private, only the first 8 KiB
  is read into the kernel); the page that holds the end of a writable segment's file bytes is copied with its tail zeroed.
  `coal.execcopy=1` on the kernel command line makes `exec` copy segments again (for comparisons). The cache is trimmed by
  the out-of-memory path (`mc_shrink`: clean pages that nothing maps).
- Clean cache has no size limit. The page cache and ext2's buffer cache grow until less than 1/16 of low memory is free;
  then `cache_reclaim` (`kernel/memory/reclaim.c`) frees the entries used longest ago in either of them. It also runs when
  the heap or the frame allocator finds no page, before the allocation fails, and before the OOM killer. It only frees
  clean entries, does no I/O and only tries locks. `/proc/cachestat` counts hits, misses and dropped entries of each cache
  and the disk commands behind them; `MemAvailable` in `/proc/meminfo` includes the clean pages.
- User pointers are accessed through `uaccess.asm` with an exception table
  (`kernel/cpu/exception_table.c`): a fault inside a copy returns `-EFAULT`. SMAP is enforced:
  the copy routines bracket their accesses with `stac`/`clac`, any other kernel touch of user memory
  faults. A kernel-mode fault without a fixup panics (`kernel_fault_panic`).

## CPU state

`struct percpu` (`include/kernel/cpu/percpu.h`) is reached through GS in kernel mode: self pointer,
the kernel stack top that SYSCALL loads, the scratch slot for the user stack pointer, the current
task, and the GDT, TSS and IST stacks (`#DF`, NMI, `#MC`). Entry stubs `swapgs` when they come from
ring 3; NMI and `#DF` use the paranoid variant that tests the GS base instead. The user FS and GS
bases are saved per process and loaded on switch (`arch_prctl`, WRFSBASE/WRGSBASE when available).
Interrupts, exceptions and SYSCALL all build the same 176-byte `isr_frame_t` (`include/kernel/cpu/isr_frame.h`),
which fork, execve and signal delivery read and rewrite; the syscall frame is at the top of the kernel
stack, so a handler finds it with `user_regs()`.

## Processes and scheduling

- A process is a thread group (`tgroup_t`: group id, parent, children, process group and session, exit
  status, resource limits, CPU time, the real-time interval timer, signals aimed at the group). Each thread
  is a `pcb_t` (`include/kernel/process/process.h`) with its own id, signal mask and pending set, FS/GS
  bases, `clear_child_tid` and robust list. The address space (`mm->users`), descriptor table (256),
  signal dispositions and cwd/umask are separate reference-counted objects that `clone` shares or
  copies; fork copies them, execve replaces the address space and closes `O_CLOEXEC` descriptors.
  The task list, the group lists and the child links are protected by one spinlock (`tasklist_lock`);
  a task that sleeps drops it first. Shared objects are counted with atomics and have their own locks.
- EEVDF scheduler (`scheduler.c`): Linux nice weights, eligibility by lag, earliest virtual
  deadline first, two red-black trees, 3 ms slices (0.75 ms for tasks that sleep a lot). A running
  task keeps the CPU until its slice ends. System calls run with interrupts on, so a task in the
  kernel can be preempted.
- Timers (`drivers/timer/`): `clock_ns()` counts the TSC (calibrated against the PIT). All kernel
  timers live in one hierarchical timer wheel (`timer.c`, millisecond resolution). One clock event
  device is armed for the earliest deadline only: TSC-deadline or one-shot local APIC timer
  (`lapic.c`), else the PIT in one-shot mode, else (no TSC) a 1 kHz periodic PIT. An idle system
  takes almost no timer interrupts; `/proc/interrupts` shows the counts.
- Blocking uses wait queues (`drivers/wait.c`): tty, serial, pipes and `poll`/`select`
  sleep until a driver wakes them. `poll` asks each driver for readiness. A restartable call
  interrupted by a `SA_RESTART` handler is restarted by rewinding `rip` over the 2-byte `syscall`.
- The x87 and SSE registers are switched lazily (`fpu.c`): CR0.TS is set when the running task is
  not the owner and the `#NM` trap swaps FXSAVE64 images. A new process starts from a clean image.
  The kernel itself is built with `-mgeneral-regs-only`.
- Out of memory (`oom.c`): a fault that finds no frame kills the process with the most resident
  pages (never init), logs one line and lets the faulting task retry.
- `fork`, `execve` (`exec.c`, `elf_loader.c`), `wait4`, sessions and process groups
  follow Linux. Signals use the Linux layout (mask bit n-1, 64 signals): default actions in
  `signal.c`, user handlers on an x86_64 `rt_sigframe` (ucontext, siginfo, FXSAVE image, 128-byte
  red zone skipped, `sigaltstack` honoured) built on return from system calls and interrupts
  (`syscall_signal.c`). A handler without `SA_RESTORER` is accepted but delivery raises `SIGSEGV` (no kernel restorer), as on Linux.

Threads (`process_clone` in `process.c`): `clone` and `clone3` take the `CLONE_*` flags Linux needs for
pthreads (`VM`, `FS`, `FILES`, `SIGHAND`, `THREAD`, `SYSVSEM`, `SETTLS`, `PARENT_SETTID`, `CHILD_SETTID`,
`CHILD_CLEARTID`) plus `VFORK` and `PARENT`. A thread's exit clears and wakes `clear_child_tid` and walks
its robust list (`futex.c`). `exit` ends one thread, `exit_group` or a fatal signal ends the group by
sending every other thread `SIGKILL`; the group becomes a zombie when its last thread is gone and
`wait4` reaps it as a unit. `execve` in a thread (`process_de_thread`) kills the others, takes over the
group id and unshares the descriptor table, handlers and cwd. A signal to the process is claimed
atomically by the first thread that does not block it; `tkill` and `tgkill` aim at one thread.

Futex (`futex.c`): 64 hash buckets, each with a spinlock. A private futex is keyed by (address space,
address), a shared one by its physical page. The user word is read through the kernel direct map while the
bucket lock is held, and a waker marks the waiter and wakes it under the same lock, so a wake cannot fall
between the check and the sleep. Timeouts use the task's sleep timer.

Events (`fs/vfs/event.c`, `cpu/syscall_event.c`): `eventfd`, `timerfd` and `signalfd` are anonymous vnodes
installed in the descriptor table; `epoll` keeps a list of (descriptor, open file) items and asks each
file's `poll` hook for its state. A waiter sleeps on `drv_poll_queue`, which every wake-up of any wait
queue also wakes, then rescans. Edge triggering compares with the state at the previous scan and treats
every ready item as new after a wake-up (`drv_wake_gen`). This costs a scan per wake-up and gives no
per-file back-pointers; `epoll` over thousands of descriptors is not cheap.

## SMP (experimental)

`coal.smp=N` on the kernel command line starts N-1 application processors (default 1: no other CPU is started and the kernel behaves as
before). The gateway sets it with `COAL_CPUS=N`. Opt-in, not yet the default, and **SMP guests are not replayable**: record/replay and the
deterministic icount suites run with one CPU; fork and snapshots work with several (`fork/vm_2cpus`) (`coaltest --smp N` turns recording and output comparison off; verdicts only, multi-threaded TCG).

- One big kernel lock (`kernel/sync/bkl.c`, ticket lock). Kernel code runs with it held. It is taken on
  entry from user mode and by interrupts that find the CPU idle, kept across context switches and dropped on every return to user mode
  and before `hlt`. NMI, double fault, machine check and the IPIs never take it. User-mode code runs in parallel; kernel work does not.
  `/proc/bklstat` has the TSC ticks since SMP started and the ticks the lock was held and waited for, and counts the fast calls below.
  A CPU that waits halts after a short spin and is woken when its turn comes, the boot CPU too.
- Fast calls (`kernel/cpu/syscall_fast.c`): with several CPUs a call in this table is first tried without the big kernel lock, with interrupts
  off. It either does the whole call or changes nothing and goes back to the ordinary version under the lock. `read` of cached file data is
  the only one so far. It only tries the locks of the ordinary read; a missing page, a due access time, more than 64 KiB or dirty mapped
  pages send it back. `coal.bkl=read` (or `all`) puts calls back under the lock. `debug/racecheck` looks for data that such code and the
  holder of the lock both touch (`docs/testing/racecheck.md`).
- Per-CPU run queues (EEVDF each, `struct runq`), per-CPU idle tasks, wake-ups on an idle or the least loaded CPU, idle CPUs steal a
  waiting task from a busy one. A thread is placed by the average virtual runtime as of now, with the running thread's uncharged time,
  so a thread that ran alone does not wait for a newcomer to catch up. Per-CPU GDT/TSS/GS base, LAPIC timer and FPU owner (the FPU state is saved eagerly when switching away).
- IPIs: 0xF0 reschedule, 0xF1 TLB shootdown (every page-table change of a mapped page goes through `paging_invalidate_page`), 0xF2 stop,
  0xF3 call. `/proc/cpuinfo` and `sched_getaffinity` list every CPU; the vDSO `getcpu` reads the CPU number from a GDT segment limit.
- Tests: `coaltest --smp N` and `coaltest --smp-profile` fail a run whose guest does not report `smp: N of N CPUs up`; `thr_smp` needs
  N busy threads on N different CPUs; `tools/bench/smp_scaling.sh` measures scaling and the share of time the lock is held.

## System calls

One table indexed by the Linux x86_64 number (`kernel/cpu/syscall.c`, numbers in
`include/libc/syscall_numbers.h`, checked by `scripts/check_syscall_numbers.sh`); handlers are
grouped in `syscall_fs.c`, `syscall_proc.c`, `syscall_mm.c`, `syscall_signal.c`,
`syscall_misc.c`, `syscall_poll.c`, `syscall_socket.c`, `syscall_user.c` (user-space path and
argument copying). [syscalls.md](syscalls.md) lists them.

The entry is SYSCALL (`kernel/cpu/syscall.asm`): the stub swaps GS and stacks by hand, builds the frame,
calls the dispatcher with `rdi rsi rdx r10 r8 r9` and returns with SYSRET unless the frame asks for IRET
(non-canonical or kernel `rip`, single-stepping, a changed code segment). `FMASK` clears IF, DF, TF, IOPL,
NT, RF and AC. There is no `int 0x80`, no sysenter and no socketcall. Every process maps a read-only
seqlock time page and the vDSO at the top of user space (`kernel/process/vdso.c`,
`include/kernel/cpu/vdso_abi.h`); exec announces the vDSO through AT_SYSINFO_EHDR (with the rest of the
x86_64 auxiliary vector: PHDR, PHENT, PHNUM, PAGESZ, ENTRY, RANDOM, HWCAP, HWCAP2, EXECFN, PLATFORM,
MINSIGSTKSZ). The vDSO exports `__vdso_clock_gettime`, `__vdso_gettimeofday`, `__vdso_time` and
`__vdso_getcpu` (version `LINUX_2.6`). The clock is the TSC calibrated against the PIT
(`kernel/drivers/timer/clock.c`).

## File systems

`kernel/fs/vfs` is a dentry/inode VFS.

- Objects: `super_block` (one per mounted file system), `inode` (type, mode, owner, size, link count, times),
  `dentry` (name, parent, inode, a negative entry when the name does not exist) and `mount` (a dentry covered by
  another file system). A `struct path` is a (mount, dentry) pair; `file_t` holds a path, flags and the offset.
- Path walk (`namei.c`): iterative, with a stack of frames for the remaining text of each symbolic link being
  followed (at most 40, then `ELOOP`). It crosses mounts and `..` at mount roots, checks search permission per
  component, and tracks trailing slashes through links. `LOOKUP_*` flags select follow, parent, directory and
  empty-path behaviour; the `*at` calls start from a directory descriptor or the working directory.
- Locking, from outermost: the global rename lock (cross-directory renames only), the parent directory mutex, the
  child inode mutex, then `dcache_lock`, a spinlock that protects the dentry hash, the child lists and reference counts and is never held
  across a sleep or a driver call. File data and `i_size` are guarded by the inode mutex; `flock.c` has one spinlock
  and wait queue for all file locks. Nothing relies on interrupts being off for exclusion, so the same code is
  correct with more than one CPU.
- `fd` table (`files_struct`): reference counted so that shared tables work, grows on demand up to
  `RLIMIT_NOFILE`, with a close-on-exec bitmap. Descriptors point to `sys_file_t`, which carry the open file
  description (offset, flags, locks).
- Drivers implement `struct super_operations`/`inode_operations`. tmpfs and ext2 are native. FAT16/32 (with long file names,
  on the ATA or virtio disk, through the buffer cache), devfs and procfs sit behind `legacy.c`, an adapter that
  turns the dentry operations into the path-based driver interface they were written for.

Mounts: ext2 on `/` (the boot disk; FAT16 with `rootfstype=fat`); tmpfs on `/tmp` (mode 1777), `/run` (0755) and `/dev/shm` (1777); devfs on `/dev`;
procfs on `/proc`; pipefs for pipes.

tmpfs (`kernel/fs/tmpfs`): pages are allocated on first write, so a hole reads as zeros and costs nothing, and
are charged against the mount's `size=` (default half of physical memory; `nr_inodes=`, `mode=`, `uid=` and `gid=`
are also accepted). It stores owners, modes, times, hard links, symbolic links, FIFOs, sockets and device nodes,
and supports `fallocate` (including hole punching), `rename` with `RENAME_NOREPLACE` and `RENAME_EXCHANGE`, and
`sendfile`/`copy_file_range` without a bounce through user space. FAT cannot hold links or owners and
reports 0644/0755 from the read-only attribute.

ext2 (`kernel/fs/ext2`): the root file system. Revision 1 with 128 or 256 byte inodes, 1, 2 and 4 KiB blocks,
`sparse_super`, `filetype`, `large_file` and `ext_attr` (extended attributes in one block per inode); an unknown INCOMPAT feature refuses the mount, an unknown RO_COMPAT feature
mounts read-only. File data goes through the page cache (all indirection levels, holes, truncate and extend);
directories are linear. It supports create, unlink, mkdir, rmdir, rename (with the `..` fix-up and the Linux rules for
ancestors and non-empty targets), hard links, fast and slow symbolic links, FIFOs, device nodes, socket inodes,
owners, modes, times, orphan handling, `statfs`, `fsync`/`fdatasync`/`sync`/`syncfs` and permission checks with a root
bypass. The volume is marked not clean while mounted and clean at unmount and at `reboot`/power-off; an unclean mount
is logged. Locks, from outermost: inode mutex, `sync_lock`, `bc_lock` (a spinlock over the block cache, never held
across I/O), per-group allocation spinlocks.

Consistency model. There is no journal, so the driver orders its writes:

- File data reaches the disk before the metadata that points at it. `ext2_sync_fs` writes the dirty pages, flushes the
  disk, then writes the metadata buffers; a data `write` is a unit that a sync waits for, so a sync never writes an
  inode whose size runs ahead of its data.
- Metadata buffers carry dependencies (`eb_order`): a block pointer after the bitmap bit, a directory entry after the
  inode it names, an inode after the indirect blocks it uses, a freed bitmap bit after the inode that dropped the
  block. The flush writes buffers in rounds of independent blocks with a disk flush between rounds. A rename orders
  the new name before the removal of the old one (`strong` edge) and is settled with the data of the files it moves.
- A rename over a file holds the old inode back: until the new directory entry is on the disk, the inode table is written with the old
  inode as it was, and once more afterwards. A power cut leaves the old or the new file, not neither (`ext2/replace_host`).
- With more than 1/8 of low memory dirty, a writer wakes the flush thread; only past 1/5 does it write back itself.
- Freed blocks and inodes are not reused until the sync that made their removal durable (two generations of
  per-group pending maps).
- After a power cut a disk can hold only these damage classes: leaked blocks and inodes, wrong free counters,
  unattached inodes, a directory entry for a file whose inode was not written yet, and (for files that were not
  fsynced) data that ends early or holes. `e2fsck -fy` repairs all of them, and every file whose `fsync` had returned
  reads back with its contents. `tools/ext2crash` checks this (see `docs/testing/README.md`).

Image build (`scripts/mkext2.py`, CMake): `mke2fs -d` on a staging tree, then `debugfs` fixes owners and times, with a
fixed UUID, hash seed and `SOURCE_DATE_EPOCH`, so the image is byte-identical for the same tree and needs no root. The
size is the cache variable `COAL_ROOT_SIZE_MB` (default 256, sparse). `e2fsck -fn` verifies every image of the build.
`disk.img` is the ext2 root; `disk.pristine.img` is the same image, which no VM writes to; `disk-fat.img` is the FAT16 root for the FAT suite. The virtio-blk disk is the default
machine; `root=` and `rootfstype=` select another disk or file system.

- devfs on `/dev`: `console`, `tty`, `null`, `zero`, `random`, `urandom`, `ttyS0` (kernel log), `ttyS1`
  (MCP link).
- procfs on `/proc`: `meminfo`, `uptime`, `version`, `mounts`, `sys/`, `<pid>/status`, `self`.
- pipefs: pipes (`pipe`, `pipe2`), a 64 KiB ring of lazily allocated pages per direction.

### AF_UNIX

`kernel/net/unix.c` (the socket layer) and `kernel/cpu/syscall_unix.c` (marshalling at the user boundary).

- Types: stream, dgram and seqpacket, `socketpair` and `socket`. Names are filesystem paths (the socket is an
  `S_IFSOCK` inode on tmpfs, found again through `inode->sock`) or abstract (a list searched under the lock, by
  type and bytes, and autobind picks a free name of five hex digits).
- State: one `unix_lock` spinlock and one wait queue (`unix_wq`) for the whole subsystem. Sleepers re-check
  their condition after each `drv_wake_all`, which also wakes `poll` waiters, so readiness and blocking use one
  path. Messages are queued as boxed buffers with the sender's credentials and any carried descriptors, and
  freed after the lock is dropped.
- Lifetime: a socket is reference counted by the descriptor, by its peer, and by the accept queue of a listener.
  Descriptors in flight (`SCM_RIGHTS`) hold a reference to the open file, so a socket sent over a socket stays
  alive until received or the receiver closes. A cycle of sockets that carry each other (or a socket sent over itself) is found by a collector (`unix_gc`) that
  runs when a descriptor closes while messages carrying descriptors are queued: a socket whose open file is held only by
  queued messages is a candidate, sockets reachable from a descriptor or a listener are live, and the queues of the rest are
  dropped.
- Control messages: `SCM_RIGHTS`, `SCM_CREDENTIALS` (a non-root sender may only pass its own pid, uid and gid), `SO_PASSCRED`, `SO_PEERCRED` (recorded at `connect`/`socketpair`).

## Drivers

VGA text console with a VT100 subset (`terminal.c`; o-slash glyphs are uploaded into the VGA font
and UTF-8 for U+00A0..U+00FF is mapped to Latin-1/CP437), line discipline with
canonical/raw modes and job-control signal keys (`tty.c`), PS/2 keyboard with a
Norwegian keymap, lock-key LEDs and an ESC prefix for Alt, 16550 UART with interrupt-driven rings (`serial.c`), PIT, ATA
with LBA48 and PIIX bus-master DMA (`block_device.c`; the PRD table and buffers sit below 4 GiB). PCI bus 0 scan (`pci.c`) and an Intel e1000
(82540EM) NIC with MMIO mapped through `ioremap()`, 32 RX and 16 TX
64-bit descriptors, interrupt-driven RX with a 10 ms poll fallback (`net/e1000.c`).

virtio (`kernel/drivers/virtio/`, details in `docs/agent-vm/virtio.md`): a core with modern-only feature
negotiation, split virtqueues, PCI and MMIO (`virtio_mmio.device=` on the command line) transports, and
block (`vda`, selectable with `root=`), console (`/dev/hvc0`), rng and vsock drivers. `AF_VSOCK` stream
sockets live in `kernel/net/vsock.c`. DMA memory and MMIO mappings come from `memory/dma.c`.

## Network

`kernel/net`: Ethernet, ARP cache, IPv4 (fragments dropped), ICMP echo and port unreachable,
UDP, a DHCP client with renewal (T1 unicast, T2 broadcast) and static fallback (10.0.2.15/24),
and TCP (RTO with backoff, slow start, a bounded out-of-order queue of four ranges kept in the
receive ring, 16 KiB buffers that a connection gets with its first data, at most 8192 connections, a
listen backlog of up to 4096 that drops the oldest half-open connection when full, MSS clamped to
[536, MTU-40]). Packets to 127.0.0.0/8 or the own address go through a 32-packet loopback queue that
is emptied at the end of each call that sends (`net_lo_drain`), so local sockets work without a NIC. A
packet that finds the queue full is lost, so code that sends many in one call empties it in between. `socket.c` exposes the protocols as fds through a sockfs vfs driver;
`syscall_socket.c` implements the Linux socket calls. No IPv6 or fragment reassembly.

## Security

**Threat model.** The guest programs are untrusted: they may pass any argument, forge any structure they hand to the
kernel (signal frames, control messages, socket addresses, ELF files), race their own threads and exhaust any resource
they are allowed to name. The host devices (virtio block, console, rng, vsock, and the PCI configuration space that
describes them) are semi-trusted: they are assumed to follow the specification, but a bug or a hostile peer must make
the device fail, never the kernel. The host that runs QEMU, the kernel image and the boot command line are trusted
(`coal.seed=` makes the generator deterministic on purpose, for tests). Side channels, physical access and a hostile
boot loader are out of scope. The details of the 2026-11 audit are in `docs/security/audit-2026-11.md`.

**Credentials.** A process has real and effective ids; uid 0 is all-powerful (there are no capability sets). For
everyone else the Linux rules apply: `kill`/`tkill`/`tgkill` and the `sched_*` and `setpriority` calls need a matching
uid (`SIGCONT` also within the session), `prlimit64` on another process needs matching ids, `setpgid` and `setsid`
follow the session rules, `reboot`, `syslog`, `mount`, `umount2` and `mknod` of devices need root, and binding a port
below 1024 fails with `EACCES`. `chroot`, `settimeofday` and `sethostname` are not implemented (`ENOSYS`).

**Entering and leaving the kernel.** Every entry from user mode runs `swapgs` first and every return runs it last; the
user's GS base lives in `IA32_KERNEL_GS_BASE` while the kernel runs, so nothing reads it through a `swapgs` window with
interrupts on. The NMI, `#DF` and `#MC` stubs decide which GS is loaded by comparing the base with the per-CPU range,
not by its sign bit (user code can load any canonical address into GS). `rt_sigreturn` treats the frame as
untrusted: selectors are forced to the user ones, RFLAGS is masked to the user-settable bits, a non-canonical or
kernel RIP or RSP ends the process with `SIGSEGV`, and the FXSAVE image is checked against the CPU's MXCSR mask before
`fxrstor`. A fault of the final `iretq` (`#GP`, `#SS`, `#NP`) is recognised by its return address and turned into a
user fault with the kernel GS state intact. `AC` is cleared on entry when SMAP is on.

**User memory.** Every access goes through `copy_from_user` and friends with an exception-table fixup. Lengths taken
from user structures are compared by subtraction, never by addition (`cmsg_len`, `iov_len`, `fallocate`). Buffers
copied out are zeroed first so padding cannot carry heap contents.

**Descriptors and in-flight files.** A new descriptor number is reserved before the object that needs it is consumed
(`accept`, `socketpair`), so running out of descriptors leaves the connection queued. Messages carrying `SCM_RIGHTS`
free their files through a work list, not recursion, and a mark and sweep collector breaks cycles of sockets that
only hold each other.

**Virtio.** The split-queue ring is memory the device can write. Each queue keeps its own bookkeeping (which ids are
in use, the buffer length given to the device, the order of completions); a used-ring entry with an unknown id, a
duplicate completion, too many completions or a length beyond the buffer fails the device (`virtio_device_fail`):
it is reset, its queues stop accepting work, and its driver wakes every waiter with an error. PCI capability windows
are checked against the BAR size. `kernel/debug/virtio_selftest.c` drives the drivers with a fake device that lies in
each of these ways (debug kernel, `ksan_test` op 100).

**Resources.** Executable images are mapped demand-zero and counted against `RLIMIT_AS`; tmpfs defaults to half of
memory and refuses `size=0` as "unlimited"; the pid space, the descriptor table and the unix socket queues are
bounded; long loops (`getrandom`, `fallocate`, the collector) leave room for interrupts and signals.

**Network and randomness.** Packets from the wire with a loopback or multicast source, or a loopback destination, are
dropped; a TCP listener answers only its bind address. Initial sequence numbers, ephemeral ports and the DHCP
transaction id come from the generator, which is seeded from RDSEED or RDRAND when present, the cycle counter and
virtio-rng.

**How it is tested.** `guest/sec_test` holds one regression test per finding (also under the sanitizers on the debug
kernel); `difftest/corpus` `sec_nonroot` compares the errno of every privileged call made as uid 65534 with Linux; the
syscall fuzzer has generators and seeds for forged `rt_sigreturn` frames, control message chains and `arch_prctl`
values.

## Kernel log

`klog`/`LOG_*` (`kernel/core/log.c`) formats once and sends the line to the
screen, COM1 and a 16 KiB ring read by `syslog(2)` (`dmesg`). Levels below
`KLOG_LEVEL` (default INFO) are compiled out.

## User space

- `userspace/libc`: a small libc (stdio, stdlib, string, getopt, time, system call
  wrappers), no libgcc dependency.
- `userspace/coalbox`: BusyBox-style multi-call binary, installed as `/bin/coalbox`;
  `sh` finds the applets (cat, ls, cp, grep, ps, ...) through it.
- `userspace/sh`: shell with pipes, redirection, `&&`/`||`, background jobs, history.
- `userspace/init`, `userspace/agentd`, and tests in `userspace/tests`.

## MCP integration

`tools/coal-gateway` (host) boots the image in QEMU and talks length-prefixed JSON frames over a virtio serial port
(COM2 when there is none) to `/sbin/agentd`, which runs commands, manages background jobs with resource limits and transfers
files; the MCP front ends are `tools/coal-mcp/server.py` (stdio) and `tools/coal-gateway/gateway.py`
(stdio or HTTP). The protocol is in `docs/agent-vm/protocol.md`, the gateway in
`docs/agent-vm/gateway.md`. On COM2 the UART holds the sender back when the 8 KiB receive ring is full, so the
link is lossless and frames of up to 256 KiB need no host-side pacing.

## Source layout

```
boot/            Multiboot2 and PVH entry, GRUB configuration
kernel/          core cpu drivers fs lib memory process sync
include/kernel/  kernel headers        include/libc/  headers shared with user space
userspace/       libc coalbox sh init agentd tests hello
rootfs/etc/      files copied into the disk image
scripts/         QEMU launcher, system call number check
src/arch/x86_64/ linker scripts
```
