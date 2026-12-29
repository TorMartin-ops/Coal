/**
 * @file cred.h
 * @brief What a task may do besides its user and group ids: Linux capability sets and supplementary groups.
 *
 * Every privileged operation asks for one capability of the task's effective set. uid 0 is privileged because set*id and
 * execve give it the sets Linux gives it, not because it is 0: a root that drops a capability has lost it. There are no
 * file capabilities, no user namespaces and no setuid programs.
 */
#ifndef KERNEL_PROCESS_CRED_H
#define KERNEL_PROCESS_CRED_H

#include <kernel/core/types.h>

struct pcb;

enum {
    CAP_CHOWN, CAP_DAC_OVERRIDE, CAP_DAC_READ_SEARCH, CAP_FOWNER, CAP_FSETID, CAP_KILL, CAP_SETGID, CAP_SETUID, CAP_SETPCAP,
    CAP_NET_BIND_SERVICE = 10, CAP_NET_RAW = 13, CAP_IPC_LOCK = 14, CAP_IPC_OWNER = 15, CAP_SYS_CHROOT = 18, CAP_SYS_ADMIN = 21,
    CAP_SYS_BOOT = 22, CAP_SYS_NICE = 23, CAP_SYS_RESOURCE = 24, CAP_SYS_TIME = 25, CAP_MKNOD = 27, CAP_SETFCAP = 31, CAP_SYSLOG = 34,
    CAP_LAST_CAP = 40
};
#define CAP_BIT(c)  (1ull << (c))
#define CAP_ALL     (CAP_BIT(CAP_LAST_CAP + 1) - 1)

/* What the first task starts with. CAP_SYS_RESOURCE is not there: nobody can raise a hard limit (rlimit.h). */
#define CAP_INITIAL (CAP_ALL & ~CAP_BIT(CAP_SYS_RESOURCE))

#define NGROUPS_MAX 65536

/** The supplementary groups, sorted. Never changed once shared; reference counted. */
struct cred_groups {
    int      refs;
    uint32_t n;
    uint32_t gid[];
};

struct cred_caps {
    uint64_t permitted, effective, inheritable, bounding, ambient;
    bool     keep;                          /* PR_SET_KEEPCAPS: leaving uid 0 keeps the permitted set */
};

/** Does p hold cap in its effective set? */
bool cred_capable(const struct pcb *p, int cap);
/** The same for the caller; true in kernel context. */
bool capable(int cap);

/** Is gid the caller's effective group or one of its supplementary groups (Linux in_group_p)? */
bool cred_in_group(uint32_t gid);
/** Is gid among p's supplementary groups? */
bool cred_has_group(const struct pcb *p, uint32_t gid);

/** The first task: uid 0 with the capabilities of CAP_INITIAL. */
void cred_init(struct pcb *p);
/** clone: the child gets the parent's ids, groups and sets. */
void cred_fork(struct pcb *child, const struct pcb *parent);
/** execve: the sets the new program starts with; the saved ids become the effective ones. */
void cred_exec(struct pcb *p);
/** After a set*uid call: what leaving or entering uid 0 does to the sets. old holds the real, effective and saved uid before. */
void cred_uids_changed(struct pcb *p, const uint32_t old[3]);
void cred_groups_put(struct cred_groups *g);

#endif
