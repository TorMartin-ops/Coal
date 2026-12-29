/**
 * @file rlimit.h
 * @brief Resource limits (setrlimit/prlimit64) for the resources Coal enforces.
 *
 * RLIMIT_CPU: SIGXCPU at the soft limit, SIGKILL at the hard limit, counted per thread group (all its threads) in
 * timer ticks (children start at zero, as on Linux). RLIMIT_AS: mmap and brk fail with ENOMEM
 * above the limit (the stack is not counted). RLIMIT_FSIZE: a write or truncate past it gets SIGXFSZ and EFBIG.
 * RLIMIT_NOFILE: descriptors at or above it cannot be opened (EMFILE). RLIMIT_NPROC: fork fails with EAGAIN; Coal has a
 * single user, so the limit applies to every process in the system. Raising a hard limit is
 * EPERM: nothing in Coal holds CAP_SYS_RESOURCE. RLIMIT_NICE: how far setpriority may go down without CAP_SYS_NICE.
 * RLIMIT_STACK: how far the stack grows, never beyond MM_STACK_MAX.
 * Kept without an effect, as there is nothing they could limit: CORE (no core files), MEMLOCK (nothing is ever paged out),
 * LOCKS (ignored by Linux as well), SIGPENDING (signals do not queue), MSGQUEUE (none exist), RTPRIO and RTTIME (no real-time
 * policies). su and runuser set all of them. DATA and RSS are not enforced: they are "unlimited", and only that can be set.
 *
 * A limit that stopped a process is recorded in its rl_hits mask, merged into the parent when
 * the process exits, and shown in /proc/<pid>/status (RlimitHits).
 */
#ifndef KERNEL_PROCESS_RLIMIT_H
#define KERNEL_PROCESS_RLIMIT_H

#include <kernel/core/types.h>

struct pcb;
struct tgroup;

#define RLIM_INFINITY (~0ull)

#define RLIMIT_CPU    0
#define RLIMIT_FSIZE  1
#define RLIMIT_STACK  3
#define RLIMIT_CORE   4
#define RLIMIT_NPROC  6
#define RLIMIT_NOFILE 7
#define RLIMIT_MEMLOCK 8
#define RLIMIT_AS     9
#define RLIMIT_LOCKS  10
#define RLIMIT_SIGPENDING 11
#define RLIMIT_MSGQUEUE 12
#define RLIMIT_NICE   13
#define RLIMIT_RTPRIO 14
#define RLIMIT_RTTIME 15
#define RLIMIT_NLIMITS 16

enum { RL_CPU, RL_NPROC, RL_AS, RL_FSIZE, RL_NOFILE, RL_CORE, RL_STACK, RL_NICE, RL_MEMLOCK, RL_LOCKS, RL_SIGPENDING, RL_MSGQUEUE,
       RL_RTPRIO, RL_RTTIME, RL_COUNT };        /* index into tgroup.rlim */
#define RL_HIT(r) (1u << (r))

struct rlim { uint64_t cur, max; };

/** Resets p's limits to unlimited. */
void rlimit_init(struct tgroup *p);
/** Limits are inherited; the CPU clock of a new process starts at zero. */
void rlimit_fork(struct tgroup *child, const struct tgroup *parent);

/** Linux setrlimit semantics for one resource; 0 or -errno. */
int rlimit_set(struct tgroup *p, uint32_t resource, uint64_t cur, uint64_t max);
/** Current limits of one resource (RLIM_INFINITY when not enforced); -EINVAL for a bad resource number. */
int rlimit_get(const struct tgroup *p, uint32_t resource, uint64_t *cur, uint64_t *max);

/** Charges CPU time of the running process (from the scheduler) and signals at the limits. */
void rlimit_charge(struct tgroup *p, uint64_t delta_ns);

/** CPU time charged to the group, in nanoseconds: both parts of the count read in one step. */
uint64_t rlimit_cpu_ns(const struct tgroup *p);

/** Nanoseconds of CPU time left before the next limit acts (call only if cpu_next != RLIMIT_CPU_NEVER). */
uint64_t rlimit_cpu_left_ns(const struct tgroup *p);

#define RLIMIT_CPU_NEVER 0xFFFFFFFFu

/** Merges the limit hits of an exiting process into its parent. */
void rlimit_exit(struct tgroup *p);

/** fork: false (and the hit is recorded) if the process count would exceed RLIMIT_NPROC. */
bool rlimit_fork_allowed(struct pcb *parent);
/** mmap/brk: false (and the hit is recorded) if growing the address space by grow bytes would exceed RLIMIT_AS. */
bool rlimit_vm_allowed(struct pcb *p, size_t grow);

/** Comma-separated names of the hits in mask ("none" for 0), for /proc. */
size_t rlimit_hits_text(uint32_t mask, char *out, size_t size);

#endif
