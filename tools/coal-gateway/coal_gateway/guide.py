"""Texts the gateway shows to the client: server instructions and the Coal OS system guide."""

GUIDE_URI = "coal://guide"
INSTRUCTIONS = (
    "Drives a Coal OS virtual machine (a small Linux-compatible x86_64 OS) in QEMU. You have full control: "
    "commands run as root inside the VM, which is the sandbox. Call coal_guide once for the system guide "
    "(layout, commands, limits). Start with coal_boot, then use coal_run, coal_read_file, coal_write_file, "
    "coal_ls, coal_ps, coal_sysinfo; coal_spawn starts a long command as a job you poll with coal_job_status and coal_job_output; coal_kernel_log shows what the kernel printed. "
    "coal_screen and coal_keys show the console and type on it, for interactive programs such as /usr/bin/snake; they need coal_boot screen=true. "
    "Changes persist on the disk image across reboots. Before risky changes run coal_snapshot; "
    "coal_restore or coal_reset undo any mistake. Never overwrite /sbin/init, /sbin/agentd or /bin/sh "
    "without a snapshot: agentd and the shell are how you reach the VM. Call coal_shutdown when finished.")

GUIDE = """Coal OS system guide

WHAT IT IS
A small x86_64 kernel with the Linux ABI: Linux ELF64 programs run, static or dynamic (bring the loader and libraries along).
One CPU (more with COAL_CPUS on the gateway), no network card by default (see THE MACHINE), 512 MiB RAM by default.
Users, groups and permissions work as on Linux; the tools run everything as root.

FILE SYSTEM (ext2 disk image on virtio-blk, persistent; owners, modes, hard and symbolic links, no journal)
  /bin/coalbox   one multi-call binary; applets: [ basename cat chmod clear cmp cp cut date dd df diff dirname
                 dmesg du echo edit env expr false find fold free grep gunzip gzip halt head hexdump ifconfig kill ln
                 ls md5sum mkdir mkfifo mount mv nc nice nl nslookup ping poweroff printf ps pwd rev reboot rm rmdir sed seq
                 sha256sum sleep sort stat sync tac tail tar tee test top touch tr true umount uname uniq uptime wc
                 wget which xargs xxd yes zcat
                 grep sed find xargs ls sort uniq wc tar diff sha256sum cat head take GNU's options and print GNU's
                 output (grep -rn --include, -E/-F, -w -o -A/-B/-C; sed -n/-i/-E with s///g, addresses and the
                 usual commands; find -o -not -path -prune -exec ... {} ; and +, -print0; xargs -0 -n -I;
                 tar -czf/-xzf; diff -u); grep -P, sed's e command and tar -j/-J are not there.
                 edit FILE is a full-screen editor (arrows, ^S save, ^Q quit, ^F find) you can drive with coal_keys;
                 top refreshes ps every second (q quits); nc -w SECS gives up when idle.
                 The default image has no git, python, gcc or bash. The kernel runs them: on an image that has them, or copied in
  /bin/sh        a POSIX-style shell: if/elif/else, while/until, for, case, functions, $(...) and backticks, ( )
                 subshells, { }, pipes, redirections (including 2>&1 and here-documents), && || ; &, $! $? $# $@ $1..$9,
                 ${var:-x} ${#v} ${v%x} ${v#x}, $((...)), shift, set -e/-x, trap, read, ., test/[, local, command [-v]; scripts starting
                 with #! run through their interpreter. No job control, no aliases, no arrays
  /sbin/init     PID 1: starts agentd and a login shell
  /sbin/agentd     the agent that serves this MCP server (virtio serial port; COM2 without one)
  /usr/bin       test programs: hello, libc_test, syscall_test, abi_test, and the self-checking scripts
                 sh_test.sh and applet_test.sh (run with /bin/sh /usr/bin/sh_test.sh)
  /etc /home /root /var   ordinary directories on the disk
  /tmp /run /dev/shm      tmpfs: in memory (at most half of it), empty after a reboot
  /dev           null, zero, random, urandom, tty and more;   /proc  meminfo, uptime, mounts, cpuinfo, <pid>/status, self and more

COMPILING C FOR COAL
Coal has no compiler; build on the host with tools/coal-cc and copy the result in:
  tools/coal-cc -o /tmp/prog prog.c        then   coal_write_file path=/usr/bin/prog host_path=/tmp/prog   and run it
It needs a 64-bit gcc and nasm. The exact command it runs (SRC = src/CoalOS in this repo):
  nasm -f elf64 $SRC/userspace/entry.asm -o entry.o
  gcc -m64 -ffreestanding -nostdinc -fno-stack-protector -fno-pie -fno-pic
      -Os -Wall -Wextra -fno-asynchronous-unwind-tables -ffunction-sections -fdata-sections
      -I$SRC/include prog.c $SRC/userspace/libc/*.c entry.o -nostdlib -static -no-pie -s -Wl,--gc-sections
      -T$SRC/src/arch/x86_64/user.ld -o prog
Include Coal's headers as <libc/stdio.h>, <libc/stdlib.h>, <libc/unistd.h> ... (there is no glibc; printf %f is done in integers). main(argc, argv) is the entry point.

SYSTEM CALLS
The Linux x86_64 ABI (Linux numbers and struct layouts), over 200 calls. Threads, signals, Unix and loopback sockets, symbolic and hard
links, ownership and mapped files work: a local server with a client, or a test suite with threads, can run in the VM.
Among them: clone clone3 futex fork vfork execve wait4 rt_sigaction pipe2 poll ppoll epoll_wait eventfd2 timerfd_settime signalfd4
mmap mprotect brk openat symlink readlink link rename chmod chown flock fcntl statx getdents64 sendfile socket bind listen accept4
connect socketpair sendmsg recvmsg setuid prlimit64 getrandom clock_gettime.
Not there: ptrace io_uring_setup inotify_init1 memfd_create rseq pidfd_open waitid seccomp unshare setns bpf userfaultfd.
A call that is not there returns -ENOSYS.

NETWORK
Loopback (127.0.0.1) always works. Other addresses need a network card, which the default VM does not have (see THE MACHINE): without one
ifconfig says "no network interface" and a connection "Network is down".
Commands: ifconfig, ping -c N host, nslookup name, wget [-O file] http://host/path, nc host port, nc -l port.
Coal speaks plain HTTP only: wget refuses https://. coal_download needs no network card: the host fetches http and https, then
writes the file into Coal.
With a card: TCP, UDP and ICMP over IPv4, and DHCP at boot (falls back to 10.0.2.15/24, gateway 10.0.2.2, DNS 10.0.2.3). Unless the gateway
has COAL_NET=open the card is restricted (QEMU user networking with restrict=on): the guest reaches neither the host nor its LAN nor the internet.
With COAL_NET=open it is NAT'ed: it reaches the host's loopback at 10.0.2.2, the host's LAN and the internet. Nothing
connects in unless QEMU forwards a port. No IPv6, no reassembly of IP fragments.

THE MACHINE
By default a QEMU microvm: no screen, no keyboard, no network card. coal_boot screen=true gives a "pc" with a screen and a keyboard for
coal_screen and coal_keys, and a restricted network card; stop a running VM with coal_shutdown first. COAL_NET=open on the gateway gives a pc
with an open one. A gateway with COAL_MACHINE=pc, or a QEMU without microvm, always gives a pc. coal_status names the machine.

LIMITS
ext2 volume (256 MiB sparse image). 1024 descriptors per process (hard limit 4096). coal_run keeps the first 2000 and the last 6000
bytes of each output stream (head_bytes / tail_bytes change that); the full output, up to 4 MiB, is
written to a file in the VM whose path is returned, so read the middle with coal_read_file offset/max_bytes.
Every command runs non-interactively: stdin is /dev/null, there is no terminal, PAGER=cat EDITOR=true
CI=1 TERM=dumb GIT_TERMINAL_PROMPT=0. The default timeout is 120 s (max 600 s); on timeout the whole
process group is killed. For anything long use coal_spawn, which returns a job_id at once: coal_job_status
(wait_ms blocks until it ends), coal_job_output (offset based tail), coal_job_signal, coal_jobs. A job
gets its own process group and optional limits (mem_mb, nproc, cpu_s); a limit that is hit is reported.
Files move in checked chunks; coal_read_file with save_to fetches the whole file, without it the
default is 64 KiB (max 4 MiB). save_to and host_path only work under the gateway's COAL_HOST_ROOTS,
and save_to replaces an existing file only with overwrite=true. coal_write_file is atomic: the file appears complete or not at all.

SAFE: ls cat ps free uptime uname dmesg, writing under /tmp /home /root, coal_kernel_log, coal_screen (with screen=true).
DESTRUCTIVE: rm/mv/cp over existing files, coal_write_file over any existing file, writing /sbin/init,
/sbin/agentd, /bin/sh or /bin/coalbox (breaks boot or the link to the VM), mount/umount, writing /dev/*.
poweroff, halt and reboot inside Coal end or restart the session (use coal_reboot / coal_shutdown instead).
Everything done to the disk persists in the image until coal_restore / coal_reset, except on a VM booted with forkable=true
or snapshot=true: its disk changes end with it.

RECOVERY
coal_snapshot NAME  saves the disk (runs sync first); on a VM booted with forkable=true it saves the whole VM, and coal_restore
NAME resumes it in about a tenth of a second.  coal_fork N  makes N copies of a forkable VM to try things in parallel (workspace_id
names each child); coal_branch_commit CHILD keeps one, coal_branch_abort drops them all.  coal_restore otherwise puts the disk back and reboots.
coal_reset  rebuilds the pristine image from the sources and reboots.  coal_reboot keeps the disk.
If agentd does not answer: coal_kernel_log (and coal_screen, with screen=true) show the state; coal_restore/coal_reset recovers
even a broken /sbin/init. coal_boot with snapshot=true discards all disk writes when the VM stops.
"""
