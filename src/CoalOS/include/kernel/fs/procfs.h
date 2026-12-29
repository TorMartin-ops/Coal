/**
 * @file procfs.h
 * @brief Minimal read-only /proc.
 *
 * Files: meminfo, uptime, version, self (= the calling process), <pid>/status
 * and <pid>/cmdline.
 *
 * procfs reads process data through the two accessors below. The process
 * layer may provide its own definitions; procfs.c carries weak fallbacks that
 * only know the calling process.
 */
#ifndef PROCFS_H
#define PROCFS_H

#include <kernel/core/types.h>
#include <kernel/process/cred.h>

#define PROC_INFO_GROUPS 64             /* supplementary groups shown in status */

typedef struct proc_info {
    uint32_t pid, tgid;
    uint32_t nthreads;
    uint32_t ppid, pgid, sid;
    uint32_t uid[3], gid[3];        /* real, effective, saved */
    struct cred_caps caps;
    bool     no_new_privs;
    uint32_t ngroups, groups[PROC_INFO_GROUPS];
    char     state;                 /* Linux letter: R running, S sleeping, Z zombie */
    char     name[16];
    char     cmdline[128];          /* arguments separated by NUL bytes */
    uint32_t cmdline_len;           /* bytes used in cmdline */
    uint32_t rl_hits;               /* resource limits that stopped it or a child (RL_HIT mask) */
    char     exe[256];              /* absolute path of the executable, empty if unknown */
} proc_info_t;

/** Fill `out` for `pid`. Returns 0 or -ESRCH. */
int proc_info_get(uint32_t pid, proc_info_t *out);
/** Store the thread ids of group `pid` in `tids`; returns how many, or -ESRCH. */
int proc_info_tasks(uint32_t pid, uint32_t *tids, int max);
/** Store up to `max` live pids in `pids`; returns how many were stored. */
int proc_info_list(uint32_t *pids, int max);

/** Replaces "/proc/self/exe" or "/proc/<pid>/exe" in path (a buffer of size bytes) by the program it is a link to. Any other name stays. */
void procfs_follow_exe(char *path, size_t size);

/** readlink of /proc/self/exe and /proc/<pid>/exe (path is the absolute name asked for). -ENOENT if it is not such a link,
 *  else the bytes copied into buf (no NUL). */
long procfs_readlink(const char *path, char *buf, size_t size);

/** If `name` is /proc/self/fd/N, /proc/<own pid>/fd/N, /dev/fd/N or /dev/stdin|stdout|stderr: stores N and returns true. */
bool procfs_fd_name(const char *name, int *fd);
/** Opens the file behind descriptor `fd` of the caller anew (what open("/dev/fd/N") means): a file with a path is reopened by
 *  that path, anything else (pipes, sockets) shares the open file description like dup. Returns the new descriptor or -errno. */
long procfs_fd_reopen(int fd, uint32_t flags, uint32_t mode);

/** Register the driver (mount it at /proc). */
int procfs_init(void);

#endif
