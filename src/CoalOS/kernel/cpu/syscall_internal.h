/* Private to the system call layer: helpers shared by syscall_*.c. */
#ifndef SYSCALL_INTERNAL_H
#define SYSCALL_INTERNAL_H

#include <kernel/cpu/syscall.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/fs/vfs/sys_file.h>
#include <kernel/memory/uaccess.h>
#include <kernel/process/process.h>
#include <kernel/process/exec.h>
#include <kernel/process/signal.h>

void proc_exec_reset(pcb_t *p);   /* handlers back to default, close-on-exec files closed */

/* Copy a NUL-terminated path from user space. 0, -EFAULT, -ENAMETOOLONG or -ENOENT (empty). */
int copy_path_from_user(const char *user, char *kbuf, size_t size);

/* argv and envp copied once from user space into a list (kernel/process/exec.h), within its limits; the list is empty
 * again after a failure. 0, -EFAULT, -E2BIG or -ENOMEM. */
long exec_args_copy(uintptr_t user_argv, uintptr_t user_envp, exec_args_t *out);


struct linux_msghdr {
    uintptr_t name;
    uint32_t namelen, pad0;
    uintptr_t iov;
    size_t iovlen;
    uintptr_t control;
    size_t controllen;
    uint32_t flags, pad1;
};

#define DECL(...) long __VA_ARGS__;
#define user_regs() user_regs_of(get_current_process())

/* Handlers; syscall.c refers to them. */
DECL(sc_read(uint32_t, uintptr_t, size_t))
DECL(sc_write(uint32_t, uintptr_t, size_t))
DECL(sc_open(uintptr_t, uint32_t, uint32_t))
DECL(sc_openat(int, uintptr_t, uint32_t, uint32_t))
DECL(sc_close(uint32_t))
DECL(sc_lseek(uint32_t, int64_t, uint32_t))
DECL(sc_pread64(uint32_t fd, uintptr_t buf, size_t count, int64_t pos))
DECL(sc_pwrite64(uint32_t fd, uintptr_t buf, size_t count, int64_t pos))
DECL(sc_readv(uint32_t, uintptr_t, unsigned long))
DECL(sc_writev(uint32_t, uintptr_t, unsigned long))
DECL(sc_dup(uint32_t))
DECL(sc_dup2(uint32_t, uint32_t))
DECL(sc_dup3(uint32_t, uint32_t, uint32_t))
DECL(sc_close_range(uint32_t, uint32_t, uint32_t))
DECL(sc_creat(uintptr_t, uint32_t))
DECL(sc_truncate(uintptr_t, int64_t))
DECL(sc_ftruncate(uint32_t, int64_t))
DECL(sc_chown(uintptr_t, uint32_t, uint32_t))
DECL(sc_fchown(uint32_t, uint32_t, uint32_t))
DECL(sc_umask(uint32_t))
DECL(sc_chmod(uintptr_t, uint32_t))
DECL(sc_fchmod(uint32_t, uint32_t))
DECL(sc_pipe(uintptr_t))
DECL(sc_pipe2(uintptr_t, uint32_t))
DECL(sc_ioctl(uint32_t, uint32_t, uintptr_t))
DECL(sc_fcntl(uint32_t, uint32_t, unsigned long))
DECL(sc_poll(uintptr_t, unsigned long, int32_t))
typedef long (*scan_fn)(void *ctx);
long poll_wait(scan_fn scan, void *ctx, int32_t timeout_ms);     /* syscall_poll.c: the wait loop of poll, select and epoll */
DECL(sc_ppoll(uintptr_t, unsigned long, uintptr_t, uintptr_t, size_t))
DECL(sc_select(int, uintptr_t, uintptr_t, uintptr_t, uintptr_t))
DECL(sc_pselect6(int, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))
DECL(sc_access(uintptr_t, uint32_t))
DECL(sc_statfs(uintptr_t, uintptr_t))
DECL(sc_fstatfs(uint32_t, uintptr_t))
DECL(sc_link(uintptr_t, uintptr_t))
DECL(sc_symlink(uintptr_t, uintptr_t))
DECL(sc_readlink(uintptr_t, uintptr_t, long))
DECL(sc_mkdir(uintptr_t, uint32_t))
DECL(sc_rmdir(uintptr_t))
DECL(sc_unlink(uintptr_t))
DECL(sc_rename(uintptr_t, uintptr_t))
DECL(sc_utime(uintptr_t, uintptr_t))
DECL(sc_sync(void))
DECL(sc_fsync(uint32_t))
DECL(sc_mount(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))
DECL(sc_umount2(uintptr_t, uint32_t))
DECL(sc_chdir(uintptr_t))
DECL(sc_getcwd(uintptr_t, size_t))
DECL(sc_stat(uintptr_t, uintptr_t))
DECL(sc_fstat(uint32_t, uintptr_t))
DECL(sc_newfstatat(int, uintptr_t, uintptr_t, uint32_t))
DECL(sc_getdents64(uint32_t, uintptr_t, size_t))
DECL(sc_lstat(uintptr_t, uintptr_t))
DECL(sc_statx(int, uintptr_t, uint32_t, uint32_t, uintptr_t))
DECL(sc_fchdir(uint32_t))
DECL(sc_flock(uint32_t, uint32_t))
DECL(sc_fallocate(uint32_t, int, int64_t, int64_t))
DECL(sc_setxattr(uintptr_t, uintptr_t, uintptr_t, size_t, int))
DECL(sc_lsetxattr(uintptr_t, uintptr_t, uintptr_t, size_t, int))
DECL(sc_fsetxattr(uint32_t, uintptr_t, uintptr_t, size_t, int))
DECL(sc_getxattr(uintptr_t, uintptr_t, uintptr_t, size_t))
DECL(sc_lgetxattr(uintptr_t, uintptr_t, uintptr_t, size_t))
DECL(sc_fgetxattr(uint32_t, uintptr_t, uintptr_t, size_t))
DECL(sc_listxattr(uintptr_t, uintptr_t, size_t))
DECL(sc_llistxattr(uintptr_t, uintptr_t, size_t))
DECL(sc_flistxattr(uint32_t, uintptr_t, size_t))
DECL(sc_removexattr(uintptr_t, uintptr_t))
DECL(sc_lremovexattr(uintptr_t, uintptr_t))
DECL(sc_fremovexattr(uint32_t, uintptr_t))
DECL(sc_sendfile(uint32_t, uint32_t, uintptr_t, size_t))
DECL(sc_copy_file_range(uint32_t, uintptr_t, uint32_t, uintptr_t, size_t, uint32_t))
DECL(sc_preadv(uint32_t, uintptr_t, unsigned long, int64_t))
DECL(sc_pwritev(uint32_t, uintptr_t, unsigned long, int64_t))
DECL(sc_preadv2(uint32_t, uintptr_t, unsigned long, int64_t, uint32_t))
DECL(sc_pwritev2(uint32_t, uintptr_t, unsigned long, int64_t, uint32_t))
DECL(sc_unlinkat(int, uintptr_t, uint32_t))
DECL(sc_mkdirat(int, uintptr_t, uint32_t))
DECL(sc_mknod(uintptr_t, uint32_t, uint64_t))
DECL(sc_mknodat(int, uintptr_t, uint32_t, uint64_t))
DECL(sc_symlinkat(uintptr_t, int, uintptr_t))
DECL(sc_readlinkat(int, uintptr_t, uintptr_t, long))
DECL(sc_linkat(int, uintptr_t, int, uintptr_t, uint32_t))
DECL(sc_renameat(int, uintptr_t, int, uintptr_t))
DECL(sc_renameat2(int, uintptr_t, int, uintptr_t, uint32_t))
DECL(sc_fchmodat(int, uintptr_t, uint32_t))
DECL(sc_fchmodat2(int, uintptr_t, uint32_t, uint32_t))
DECL(sc_fchownat(int, uintptr_t, uint32_t, uint32_t, uint32_t))
DECL(sc_lchown(uintptr_t, uint32_t, uint32_t))
DECL(sc_utimensat(int, uintptr_t, uintptr_t, uint32_t))
DECL(sc_utimes(uintptr_t, uintptr_t))
DECL(sc_futimesat(int, uintptr_t, uintptr_t))
DECL(sc_faccessat(int, uintptr_t, uint32_t))
DECL(sc_faccessat2(int, uintptr_t, uint32_t, uint32_t))
DECL(sc_syncfs(uint32_t))
DECL(sc_fchdir(uint32_t))

DECL(sc_exit(int))
DECL(sc_exit_group(int))
DECL(sc_fork(void))
DECL(sc_vfork(void))
DECL(sc_clone3(uintptr_t, size_t))
DECL(sc_clone(uint64_t flags, uintptr_t stack, uintptr_t ptid, uintptr_t ctid, uintptr_t tls))
DECL(sc_execve(uintptr_t, uintptr_t, uintptr_t))
DECL(sc_wait4(int32_t, uintptr_t, uint32_t, uintptr_t))
DECL(sc_getpid(void))
DECL(sc_gettid(void))
DECL(sc_getppid(void))
DECL(sc_kill(int32_t, int))
DECL(sc_tkill(int32_t, int))
DECL(sc_tgkill(int32_t, int32_t, int))
DECL(sc_setsid(void))
DECL(sc_getsid(uint32_t))
DECL(sc_setpgid(int32_t, int32_t))
DECL(sc_getpgid(uint32_t))
DECL(sc_getpgrp(void))
DECL(sc_sched_yield(void))
DECL(sc_getpriority(int, uint32_t))
DECL(sc_setpriority(int, uint32_t, int))
DECL(sc_getrlimit(uint32_t, uintptr_t))
DECL(sc_setrlimit(uint32_t, uintptr_t))
DECL(sc_prlimit64(uint32_t, uint32_t, uintptr_t, uintptr_t))

DECL(sc_brk(uintptr_t))
DECL(sc_mmap(uintptr_t, size_t, uint32_t, uint32_t, int, long))
DECL(sc_munmap(uintptr_t, size_t))
DECL(sc_shmget(int32_t, size_t, uint32_t))
DECL(sc_shmat(int, uintptr_t, uint32_t))
DECL(sc_shmdt(uintptr_t))
DECL(sc_shmctl(int, int, uintptr_t))
DECL(sc_mprotect(uintptr_t, size_t, uint32_t))
DECL(sc_madvise(uintptr_t, size_t, int))

DECL(sc_time(uintptr_t))
DECL(sc_gettimeofday(uintptr_t, uintptr_t))
DECL(sc_clock_gettime(uint32_t, uintptr_t))
DECL(sc_clock_getres(uint32_t, uintptr_t))
DECL(sc_clock_nanosleep(uint32_t clk, uint32_t flags, uintptr_t ureq, uintptr_t urem))
DECL(sc_nanosleep(uintptr_t, uintptr_t))
DECL(sc_uname(uintptr_t))
DECL(sc_getuid(void))
DECL(sc_capget(uintptr_t, uintptr_t))
DECL(sc_capset(uintptr_t, uintptr_t))
DECL(sc_getgroups(int32_t, uintptr_t))
DECL(sc_setgroups(int32_t, uintptr_t))
long prctl_caps(int op, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5);     /* syscall_cred.c */
DECL(sc_geteuid(void))
DECL(sc_getgid(void))
DECL(sc_getegid(void))
DECL(sc_setuid(uint32_t))
DECL(sc_setgid(uint32_t))
DECL(sc_setreuid(uint32_t, uint32_t))
DECL(sc_setregid(uint32_t, uint32_t))
DECL(sc_setresuid(uint32_t, uint32_t, uint32_t))
DECL(sc_setresgid(uint32_t, uint32_t, uint32_t))
DECL(sc_getresuid(uintptr_t, uintptr_t, uintptr_t))
DECL(sc_getresgid(uintptr_t, uintptr_t, uintptr_t))
DECL(sc_reboot(uint32_t, uint32_t, uint32_t, uintptr_t))
DECL(sc_root_only(void))
DECL(sc_syslog(int, uintptr_t, int))
DECL(sc_sysinfo(uintptr_t))
DECL(sc_arch_prctl(int, uintptr_t))
DECL(sc_set_tid_address(uintptr_t))
DECL(sc_set_robust_list(uintptr_t, size_t))
DECL(sc_get_robust_list(int32_t, uintptr_t, uintptr_t))
DECL(sc_getrandom(uintptr_t, size_t, uint32_t))
DECL(sc_rt_sigreturn(void))
DECL(sc_sigaltstack(uintptr_t, uintptr_t))
DECL(sc_rt_sigaction(uint32_t, uintptr_t, uintptr_t, size_t))
DECL(sc_rt_sigprocmask(uint32_t, uintptr_t, uintptr_t, size_t))
DECL(sc_prctl(int, uintptr_t, uintptr_t, uintptr_t, uintptr_t))
DECL(sc_sched_getaffinity(int32_t, size_t, uintptr_t))
DECL(sc_sched_setaffinity(int32_t, size_t, uintptr_t))
DECL(sc_sched_getscheduler(int32_t))
DECL(sc_sched_setscheduler(int32_t, int, uintptr_t))
DECL(sc_sched_getparam(int32_t, uintptr_t))
DECL(sc_sched_setparam(int32_t, uintptr_t))
DECL(sc_sched_get_priority_max(int))
DECL(sc_sched_get_priority_min(int))
DECL(sc_sched_rr_get_interval(int32_t, uintptr_t))
DECL(sc_getrusage(int, uintptr_t))
DECL(sc_getitimer(int, uintptr_t))
DECL(sc_setitimer(int, uintptr_t, uintptr_t))
DECL(sc_alarm(uint32_t))
DECL(sc_mlock(uintptr_t, size_t))
DECL(sc_munlock(uintptr_t, size_t))
DECL(sc_mlockall(int))
DECL(sc_munlockall(void))
DECL(sc_msync(uintptr_t, size_t, int))
DECL(sc_mincore(uintptr_t, size_t, uintptr_t))
DECL(sc_mremap(uintptr_t, size_t, size_t, uint32_t, uintptr_t))
DECL(sc_pause(void))
DECL(sc_rt_sigsuspend(uintptr_t, size_t))
DECL(sc_rt_sigpending(uintptr_t, size_t))
DECL(sc_rt_sigtimedwait(uintptr_t, uintptr_t, uintptr_t, size_t))

/* syscall_event.c */
DECL(sc_eventfd(uint32_t))
DECL(sc_eventfd2(uint32_t, uint32_t))
DECL(sc_timerfd_create(int, uint32_t))
DECL(sc_timerfd_settime(int, uint32_t, uintptr_t, uintptr_t))
DECL(sc_timerfd_gettime(int, uintptr_t))
DECL(sc_signalfd(int, uintptr_t, size_t))
DECL(sc_signalfd4(int, uintptr_t, size_t, uint32_t))
DECL(sc_epoll_create(int))
DECL(sc_epoll_create1(uint32_t))
DECL(sc_epoll_ctl(int, int, int, uintptr_t))
DECL(sc_epoll_wait(int, uintptr_t, int, int32_t))
DECL(sc_epoll_pwait(int, uintptr_t, int, int32_t, uintptr_t, size_t))
DECL(sc_epoll_pwait2(int, uintptr_t, int, uintptr_t, uintptr_t, size_t))

/* syscall_socket.c */
DECL(sc_socket(uint32_t, uint32_t, uint32_t))
DECL(sc_socketpair(uint32_t, uint32_t, uint32_t, uintptr_t))
DECL(sc_bind(uint32_t, uintptr_t, uint32_t))
DECL(sc_connect(uint32_t, uintptr_t, uint32_t))
DECL(sc_listen(uint32_t, uint32_t))
DECL(sc_accept(uint32_t, uintptr_t, uintptr_t))
DECL(sc_accept4(uint32_t, uintptr_t, uintptr_t, uint32_t))
DECL(sc_getsockopt(uint32_t, int, int, uintptr_t, uintptr_t))
DECL(sc_setsockopt(uint32_t, int, int, uintptr_t, uint32_t))
DECL(sc_getsockname(uint32_t, uintptr_t, uintptr_t))
DECL(sc_getpeername(uint32_t, uintptr_t, uintptr_t))
DECL(sc_sendto(uint32_t, uintptr_t, size_t, uint32_t, uintptr_t, uint32_t))
DECL(sc_sendmsg(uint32_t, uintptr_t, uint32_t))
DECL(sc_recvfrom(uint32_t, uintptr_t, size_t, uint32_t, uintptr_t, uintptr_t))
DECL(sc_recvmsg(uint32_t, uintptr_t, uint32_t))
DECL(sc_sendmmsg(uint32_t, uintptr_t, uint32_t, uint32_t))
DECL(sc_recvmmsg(uint32_t, uintptr_t, uint32_t, uint32_t, uintptr_t))
DECL(sc_shutdown(uint32_t, uint32_t))


/* syscall_unix.c: the AF_UNIX side of the socket calls. sf is a referenced unix socket. */
sys_file_t *ux_file(uint32_t fd);              /* referenced if fd is a unix socket, else NULL */
long ux_bind(sys_file_t *sf, uintptr_t uaddr, uint32_t len);
long ux_connect(sys_file_t *sf, uintptr_t uaddr, uint32_t len);
long ux_accept(sys_file_t *sf, uintptr_t uaddr, uintptr_t ulen, uint32_t flags);
long ux_name(sys_file_t *sf, uintptr_t uaddr, uintptr_t ulen, bool peer);
long ux_sendto(sys_file_t *sf, uintptr_t buf, size_t len, uint32_t flags, uintptr_t uaddr, uint32_t alen);
long ux_recvfrom(sys_file_t *sf, uintptr_t buf, size_t len, uint32_t flags, uintptr_t uaddr, uintptr_t ulen);
long ux_sendmsg(sys_file_t *sf, uintptr_t umsg, uint32_t flags);
long ux_recvmsg(sys_file_t *sf, uintptr_t umsg, uint32_t flags);
long ux_setsockopt(sys_file_t *sf, int level, int name, uintptr_t uval, uint32_t len);
long ux_getsockopt(sys_file_t *sf, int level, int name, uintptr_t uval, uintptr_t ulen);

#endif
