/*
 * Linux x86_64 ABI structures and constants used by the system call layer.
 * Layouts match what a static Linux/x86_64 binary expects.
 */
#ifndef KERNEL_CPU_LINUX_ABI_H
#define KERNEL_CPU_LINUX_ABI_H

#include <kernel/core/types.h>

/* errno values missing from fs_errno.h */
#define ENOTSOCK        88
#define EDESTADDRREQ    89
#define EMSGSIZE        90
#define ENOPROTOOPT     92
#define EPROTONOSUPPORT 93
#define ESOCKTNOSUPPORT 94
#define EAFNOSUPPORT    97
#define EADDRINUSE      98
#define EADDRNOTAVAIL   99
#define ENETDOWN        100
#define ENETUNREACH     101
#define ECONNABORTED    103
#define ECONNRESET      104
#define ENOBUFS         105
#define EISCONN         106
#define ENOTCONN        107
#define ETIMEDOUT       110
#define ECONNREFUSED    111
#define EHOSTUNREACH    113
#define EALREADY        114
#define EINPROGRESS     115
#ifndef EOVERFLOW
#define EOVERFLOW   75
#endif
#ifndef EOPNOTSUPP
#define EOPNOTSUPP  95
#endif
#ifndef ENODATA
#define ENODATA     61
#endif

#define AT_FDCWD        (-100)
#define AT_EMPTY_PATH   0x1000
#define PATH_MAX_SYS    4096            /* Linux PATH_MAX; same limit as the VFS */

/* open(2) flags beyond the access mode live in <kernel/fs/vfs/sys_file.h> */
#define LINUX_O_CLOEXEC 02000000

/* mmap */
#define PROT_READ       1
#define PROT_WRITE      2
#define PROT_EXEC       4
#define MAP_SHARED      0x01
#define MAP_PRIVATE     0x02
#define MAP_FIXED       0x10
#define MAP_ANONYMOUS   0x20

#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1

struct linux_timespec { int64_t tv_sec; int64_t tv_nsec; };
struct linux_timeval  { int64_t tv_sec; int64_t tv_usec; };

struct linux_utsname {
    char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65];
};

struct linux_iovec { uintptr_t iov_base; size_t iov_len; };

struct linux_sigaction {                /* the kernel's struct sigaction, as rt_sigaction takes it */
    uintptr_t handler;
    unsigned long flags;
    uintptr_t restorer;
    uint64_t mask;
};

#define SA_NOCLDSTOP    0x00000001
#define SA_SIGINFO      0x00000004
#define SA_RESTART      0x10000000
#define SA_RESTORER     0x04000000
#define SA_NODEFER      0x40000000
#define SA_RESETHAND    0x80000000ul
#define SIG_DFL         0
#define SIG_IGN         1
#define SIG_BLOCK       0
#define SIG_UNBLOCK     1
#define SIG_SETMASK     2

/* fcntl */
#define F_DUPFD         0
#define F_GETFD         1
#define F_SETFD         2
#define F_GETFL         3
#define F_SETFL         4
#define FD_CLOEXEC      1

/* poll */
struct linux_pollfd { int32_t fd; int16_t events, revents; };

/* reboot */
#define LINUX_REBOOT_MAGIC1     0xfee1dead
#define LINUX_REBOOT_CMD_RESTART    0x01234567
#define LINUX_REBOOT_CMD_HALT       0xCDEF0123
#define LINUX_REBOOT_CMD_POWER_OFF  0x4321FEDC
#define COAL_REBOOT_CMD_STALL_DUMP  0x57A11D0Cu
#define COAL_REBOOT_CMD_DEADLOCK    0x57A11D0Du   /* debug kernel: magic2 0 or 1 deadlocks the caller against the other */
#define COAL_REBOOT_CMD_UNLOCK      0x57A11D0Eu   /* not Linux: logs every thread's state (the test kit asks for it on a guest timeout) */
#define COAL_REBOOT_CMD_PINGPONG    0x57A11D0Fu   /* test hook: two callers wake each other in the kernel for magic2 ms, on one CPU */
#define COAL_REBOOT_CMD_CPUCHECK    0x57A11D10u   /* test hook: the caller stays in the kernel for magic2 ms and checks what it reads of "this CPU" */
#define COAL_REBOOT_CMD_RESULT_KEY  0x57A11D12u   /* PID 1 only: copies the key of a test run ("coal.key=", CMDLINE_KEY_MAX bytes) to the 4th argument */
#define COAL_REBOOT_CMD_RESULT      0x57A11D13u   /* PID 1 only: the string at the 4th argument is the result of a test run; it goes to port 0xE9 */
#define COAL_REBOOT_CMD_SERIAL_HOLD 0x57A11D11u   /* test hook: magic2 1 holds the serial ports' interrupts back (masked at the PIC), 0 lets them through */

/* syslog(2) actions */
#define SYSLOG_ACTION_CLOSE         0
#define SYSLOG_ACTION_OPEN          1
#define SYSLOG_ACTION_READ_ALL      3
#define SYSLOG_ACTION_READ_CLEAR    4
#define SYSLOG_ACTION_CLEAR         5
#define SYSLOG_ACTION_SIZE_BUFFER   10

#endif
