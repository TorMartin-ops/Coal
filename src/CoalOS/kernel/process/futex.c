/**
 * @file futex.c
 * @brief futex(2): sleep until another thread wakes the same user address.
 *
 * Waiters sit in hashed buckets, each with its own spinlock. A futex is named by a key: (mm, address) for private
 * futexes and for private mappings, the physical address for shared mappings, so processes that map the same
 * page agree. The word is read through the kernel's direct map while the bucket lock is held, which makes the
 * check against the expected value and the enqueue one step against wake-ups (the waker changes the word first,
 * then takes the lock). A waker marks the waiter woken and wakes its task under the lock; the waiter only returns
 * after it has seen the mark or has removed itself, so its stack node never outlives the waker's use of it.
 */
#define LOG_MODULE "futex"
#include <kernel/core/log.h>
#include <kernel/debug/racecheck.h>
#include <kernel/process/futex.h>
#include <kernel/process/signal.h>
#include <kernel/drivers/timer/clock.h>
#include <kernel/cpu/linux_abi.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/memory/uaccess.h>
#include <kernel/lib/string.h>
#include <kernel/drivers/timer/timer.h>
#include <kernel/memory/paging.h>
#include <kernel/sync/bkl.h>

#define FUTEX_WAIT          0
#define FUTEX_WAKE          1
#define FUTEX_REQUEUE       3
#define FUTEX_CMP_REQUEUE   4
#define FUTEX_WAKE_OP       5
#define FUTEX_WAIT_BITSET   9
#define FUTEX_WAKE_BITSET   10
#define FUTEX_PRIVATE_FLAG  128
#define FUTEX_CLOCK_REALTIME 256
#define FUTEX_CMD_MASK      (~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME))
#define FUTEX_BITSET_MATCH_ANY 0xffffffffu

#define FUTEX_WAITERS       0x80000000u
#define FUTEX_OWNER_DIED    0x40000000u
#define FUTEX_TID_MASK      0x3fffffffu
#define ROBUST_LIMIT        2048

#define BUCKETS 64
#define NSEC    1000000000ll

struct futex_key { const void *mm; uintptr_t addr; };   /* mm is NULL for a shared mapping, addr then physical */

struct futex_q {
    struct futex_q *next, **pprev;
    struct futex_key key;
    tcb_t *task;
    uint32_t bitset;
    bool woken;
};

static struct bucket { spinlock_t lock; struct futex_q *head; } g_hash[BUCKETS];
static bool g_hash_ready;

static void hash_init(void) {
    for (int i = 0; i < BUCKETS; i++) spinlock_init(&g_hash[i].lock);
    g_hash_ready = true;
}

static struct bucket *bucket_of(const struct futex_key *k) {
    uint64_t h = ((uintptr_t)k->mm ^ (k->addr >> 2)) * 0x9E3779B97F4A7C15ull;

    if (!RACE_BENIGN(g_hash_ready)) {               /* the first futex call of all: set up once, not by two tasks at a time */
        uintptr_t flags = local_irq_save();

        if (!g_hash_ready) hash_init();
        local_irq_restore(flags);
    }
    return &g_hash[h >> 58];
}

void futex_dump(void) {
    if (!g_hash_ready) return;
    for (int i = 0; i < BUCKETS; i++)
        for (struct futex_q *q = g_hash[i].head; q; q = q->next)
            LOG_WARN("  futex waiter tid %u key mm %p addr %#lx%s", q->task && q->task->process ? (unsigned)q->task->process->pid : 0, q->key.mm,
                (unsigned long)q->key.addr, q->key.mm ? "" : " (shared, physical)");
}

static bool key_eq(const struct futex_key *a, const struct futex_key *b) { return a->mm == b->mm && a->addr == b->addr; }

static void q_add(struct bucket *b, struct futex_q *q) {
    q->next = b->head;
    q->pprev = &b->head;
    if (b->head) b->head->pprev = &q->next;
    b->head = q;
}

static void q_del(struct futex_q *q) {
    *q->pprev = q->next;
    if (q->next) q->next->pprev = q->pprev;
    q->pprev = NULL;
}

static void q_wake(struct futex_q *q) {
    q_del(q);
    q->woken = true;
    scheduler_wake(q->task);
}

/* Locks two buckets in address order (they may be the same one). */
static uintptr_t lock2(struct bucket *a, struct bucket *b) {
    if (a > b) { struct bucket *t = a; a = b; b = t; }
    uintptr_t f = spinlock_acquire_irqsave(&a->lock);
    if (a != b) (void)spinlock_acquire_irqsave(&b->lock);      /* same lock class: the checker allows the nesting */
    return f;
}

static void unlock2(struct bucket *a, struct bucket *b, uintptr_t f) {
    if (a > b) { struct bucket *t = a; a = b; b = t; }
    if (a != b) spinlock_release_irqrestore(&b->lock, f & ~(uintptr_t)0x200);
    spinlock_release_irqrestore(&a->lock, f);
}

/* The key of the futex at addr in mm, and the kernel pointer to its word; NULL if it is not mapped. */
static uint32_t *futex_word(mm_struct_t *mm, uintptr_t addr, bool priv, bool write, struct futex_key *k) {
    uint32_t *w = mm_user_word(mm, addr, write);
    uintptr_t phys = w && !priv ? mm_shared_phys(mm, addr) : 0;

    if (!w) return NULL;
    *k = phys ? (struct futex_key){ NULL, phys } : (struct futex_key){ mm, addr };
    return w;
}

/* True if w is still the kernel address of the futex word at addr: called with a bucket lock held, so with interrupts off and
 * the big kernel lock not given away. futex_word() resolved w earlier, with interrupts on: a clock event could switch tasks there,
 * and a thread on another CPU could then break copy-on-write on the page (a sibling forked) and store to the new frame, while w
 * still points into the old one. A waiter that read the old value went to sleep after the wake-up had come and gone (a lost
 * wake-up: dump_live hung at --smp 2 with a musl condition variable waiter whose node is on its stack). The page table is read without
 * mm->lock: the big kernel lock keeps the other CPUs from changing it. */
static bool word_current(mm_struct_t *mm, uintptr_t addr, const uint32_t *w, bool write) {
    BKL_ASSERT("futex word_current");
    pte_t *pte = paging_pte(mm->pgd_phys, addr, false);

    return pte && (*pte & PAGE_PRESENT) && (!write || (*pte & PAGE_RW)) &&
           (const uint32_t *)((const uint8_t *)phys_to_virt(*pte & PAGING_ADDR_MASK) + (addr & PAGING_OFFSET_MASK)) == w;
}

#define RESOLVE_TRIES 16

/* Wakes up to n waiters on key matching bitset; the bucket lock is held. */
static int wake_locked(struct bucket *b, const struct futex_key *key, int n, uint32_t bitset) {
    int woken = 0;

    for (struct futex_q *q = b->head, *next; q && woken < n; q = next) {
        next = q->next;
        if (key_eq(&q->key, key) && (q->bitset & bitset)) { q_wake(q); woken++; }
    }
    return woken;
}

static long futex_wake(mm_struct_t *mm, uintptr_t addr, int n, uint32_t bitset, bool priv) {
    struct futex_key key;

    if (!bitset) return -EINVAL;
    if (!futex_word(mm, addr, priv, false, &key)) return -EFAULT;
    struct bucket *b = bucket_of(&key);
    uintptr_t f = spinlock_acquire_irqsave(&b->lock);
    int woken = wake_locked(b, &key, n, bitset);
    spinlock_release_irqrestore(&b->lock, f);
    return woken;
}

/* ---- wait ----------------------------------------------------------------------- */

/* deadline_ns on CLOCK_MONOTONIC, 0 for none. */
static long futex_wait(uintptr_t addr, uint32_t val, uint32_t bitset, uint64_t deadline_ns, bool priv) {
    pcb_t *me = get_current_process();
    struct futex_q q = { .task = &me->task, .bitset = bitset };
    long rc;

    if (!bitset) return -EINVAL;
    uint32_t *w = NULL;
    struct bucket *b = NULL;
    uintptr_t f = 0;

    for (int i = 0; i < RESOLVE_TRIES && !b; i++) {
        if (!(w = futex_word(me->mm, addr, priv, false, &q.key))) return -EFAULT;
        b = bucket_of(&q.key);
        f = spinlock_acquire_irqsave(&b->lock);
        if (!word_current(me->mm, addr, w, false)) {
            spinlock_release_irqrestore(&b->lock, f);
            b = NULL;
        }
    }
    if (!b) return -EAGAIN;                             /* the page keeps changing under us: the caller checks the word again */
    if (__atomic_load_n(w, __ATOMIC_ACQUIRE) != val) {
        spinlock_release_irqrestore(&b->lock, f);
        return -EAGAIN;
    }
    q_add(b, &q);
    for (;;) {
        if (q.woken) { rc = 0; break; }
        if (signal_pending()) { rc = -EINTR; q_del(&q); break; }
        if (deadline_ns) {
            uint64_t now = clock_monotonic_ns();
            if (now >= deadline_ns) { rc = -ETIMEDOUT; q_del(&q); break; }
            timer_add(&me->task.sleep_timer, (uint32_t)((deadline_ns - now + 999999) / 1000000));
            me->task.state = TASK_SLEEPING;
        } else {
            me->task.state = TASK_BLOCKED;
        }
        spinlock_release_irqrestore(&b->lock, f & ~(uintptr_t)0x200);   /* off the lock, still with interrupts off */
        schedule();
        f = spinlock_acquire_irqsave(&b->lock) | (f & 0x200);
    }
    spinlock_release_irqrestore(&b->lock, f);
    return rc;
}

/* The timeout of a wait: relative on CLOCK_MONOTONIC for FUTEX_WAIT, absolute on the chosen clock for the bitset form. */
static long futex_deadline(uintptr_t uts, bool absolute, bool realtime, uint64_t *deadline) {
    struct linux_timespec ts;

    *deadline = 0;
    if (!uts) return 0;
    if (copy_from_user(&ts, (const void *)uts, sizeof(ts)) != 0) return -EFAULT;
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= NSEC) return -EINVAL;
    uint64_t mono = clock_monotonic_ns(), at = (uint64_t)ts.tv_sec * NSEC + ts.tv_nsec;

    if (!absolute) at += mono;
    else if (realtime) { uint64_t real = clock_realtime_ns(); at = at > real ? mono + (at - real) : 0; }
    *deadline = at ? at : 1;            /* 0 means no timeout: a deadline in the past is the earliest instant */
    return 0;
}

/* ---- requeue and wake-op --------------------------------------------------------- */

static long futex_requeue(pcb_t *me, uintptr_t a1, uintptr_t a2, int nwake, int nrequeue, bool priv, bool cmp, uint32_t cmpval) {
    struct futex_key k1, k2;
    uint32_t *w1 = futex_word(me->mm, a1, priv, false, &k1);

    if (!w1 || !futex_word(me->mm, a2, priv, false, &k2)) return -EFAULT;
    struct bucket *b1 = bucket_of(&k1), *b2 = bucket_of(&k2);
    uintptr_t f = lock2(b1, b2);
    long done = 0;

    if (cmp && !word_current(me->mm, a1, w1, false)) { unlock2(b1, b2, f); return -EAGAIN; }   /* stale: the caller tries again */
    if (cmp && __atomic_load_n(w1, __ATOMIC_ACQUIRE) != cmpval) { unlock2(b1, b2, f); return -EAGAIN; }
    done = wake_locked(b1, &k1, nwake, FUTEX_BITSET_MATCH_ANY);
    for (struct futex_q *q = b1->head, *next; q && nrequeue > 0 && !key_eq(&k1, &k2); q = next) {
        next = q->next;
        if (!key_eq(&q->key, &k1)) continue;
        q_del(q);
        q->key = k2;
        q_add(b2, q);
        nrequeue--;
        done++;
    }
    unlock2(b1, b2, f);
    return done;
}

static bool wake_op_cmp(uint32_t cmp, int32_t old, int32_t arg) {
    switch (cmp) {
    case 0: return old == arg;
    case 1: return old != arg;
    case 2: return old < arg;
    case 3: return old <= arg;
    case 4: return old > arg;
    case 5: return old >= arg;
    default: return false;
    }
}

static long futex_wake_op(pcb_t *me, uintptr_t a1, uintptr_t a2, int n1, int n2, uint32_t encoded, bool priv) {
    struct futex_key k1, k2;
    uint32_t op = encoded >> 28 & 7, cmp = encoded >> 24 & 15;
    int32_t oparg = (int32_t)(encoded << 8) >> 20, cmparg = (int32_t)(encoded << 20) >> 20;
    uint32_t *w2 = futex_word(me->mm, a2, priv, true, &k2);

    if (encoded >> 31) oparg = 1 << (oparg & 31);     /* FUTEX_OP_OPARG_SHIFT */
    if (!futex_word(me->mm, a1, priv, false, &k1) || !w2 || op > 4 || cmp > 5) return w2 ? -ENOSYS : -EFAULT;
    struct bucket *b1 = bucket_of(&k1), *b2 = bucket_of(&k2);
    uintptr_t f = lock2(b1, b2);

    for (int i = 0; !word_current(me->mm, a2, w2, true); i++) {     /* the operation must land in the page the process sees */
        unlock2(b1, b2, f);
        if (i == RESOLVE_TRIES || !(w2 = futex_word(me->mm, a2, priv, true, &k2))) return -EFAULT;
        b2 = bucket_of(&k2);
        f = lock2(b1, b2);
    }
    int32_t old = (int32_t)__atomic_load_n(w2, __ATOMIC_ACQUIRE), nv;

    do {
        switch (op) {
        case 0: nv = oparg; break;                    /* SET */
        case 1: nv = old + oparg; break;              /* ADD */
        case 2: nv = old | oparg; break;              /* OR */
        case 3: nv = old & ~oparg; break;             /* ANDN */
        default: nv = old ^ oparg; break;             /* XOR */
        }
    } while (!__atomic_compare_exchange_n((int32_t *)w2, &old, nv, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    long done = wake_locked(b1, &k1, n1, FUTEX_BITSET_MATCH_ANY);
    if (wake_op_cmp(cmp, old, cmparg)) done += wake_locked(b2, &k2, n2, FUTEX_BITSET_MATCH_ANY);
    unlock2(b1, b2, f);
    return done;
}

long do_futex(uintptr_t uaddr, int op, uint32_t val, uintptr_t utime, uintptr_t uaddr2, uint32_t val3) {
    pcb_t *me = get_current_process();
    int cmd = op & FUTEX_CMD_MASK;
    bool priv = op & FUTEX_PRIVATE_FLAG, real = op & FUTEX_CLOCK_REALTIME;
    uint64_t deadline;
    long rc;

    if (uaddr & 3) return -EINVAL;
    if (real && cmd != FUTEX_WAIT_BITSET) return -ENOSYS;
    switch (cmd) {
    case FUTEX_WAIT:
    case FUTEX_WAIT_BITSET:
        if ((rc = futex_deadline(utime, cmd == FUTEX_WAIT_BITSET, real, &deadline))) return rc;
        return futex_wait(uaddr, val, cmd == FUTEX_WAIT ? FUTEX_BITSET_MATCH_ANY : val3, deadline, priv);
    case FUTEX_WAKE:
        return futex_wake(me->mm, uaddr, (int)val < 0 ? 0 : (int)val, FUTEX_BITSET_MATCH_ANY, priv);
    case FUTEX_WAKE_BITSET:
        return futex_wake(me->mm, uaddr, (int)val < 0 ? 0 : (int)val, val3, priv);
    case FUTEX_REQUEUE:
    case FUTEX_CMP_REQUEUE:
        if ((int)val < 0 || (int)utime < 0) return -EINVAL;
        return futex_requeue(me, uaddr, uaddr2, (int)val, (int)utime, priv, cmd == FUTEX_CMP_REQUEUE, val3);
    case FUTEX_WAKE_OP:
        if ((int)val < 0 || (int)utime < 0) return -EINVAL;
        return futex_wake_op(me, uaddr, uaddr2, (int)val, (int)utime, val3, priv);
    default:
        return -ENOSYS;                                 /* priority inheritance futexes */
    }
}

/* ---- thread exit ------------------------------------------------------------------ */

/* A robust futex whose owner died: mark it so the next locker learns, and wake one waiter. The word is changed like every other futex
 * word, with the bucket locked and after a look that the page is still the one the process sees. The swap was made on the pointer
 * alone, with interrupts on: a sibling that forked and wrote to the page in between, or unmapped it, left the mark in a frame that
 * nobody of this process reads any more, or that belonged to somebody else by then. */
static void robust_death(pcb_t *me, uintptr_t addr) {
    for (int i = 0; i < RESOLVE_TRIES; i++) {
        struct futex_key key;
        uint32_t *w = futex_word(me->mm, addr, false, true, &key), v;

        if (!w) return;
        struct bucket *b = bucket_of(&key);
        uintptr_t f = spinlock_acquire_irqsave(&b->lock);
        bool current = word_current(me->mm, addr, w, true);

        if (current) {
            v = __atomic_load_n(w, __ATOMIC_ACQUIRE);
            while ((v & FUTEX_TID_MASK) == me->pid) {
                if (!__atomic_compare_exchange_n(w, &v, (v & FUTEX_WAITERS) | FUTEX_OWNER_DIED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
                if (v & FUTEX_WAITERS) wake_locked(b, &key, 1, FUTEX_BITSET_MATCH_ANY);
                break;
            }
        }
        spinlock_release_irqrestore(&b->lock, f);
        if (current) return;
    }
}

static void exit_robust_list(pcb_t *me) {
    struct { uintptr_t next; long offset; uintptr_t pending; } head;
    uintptr_t entry, pending, next;

    if (!me->robust_list || copy_from_user(&head, (const void *)me->robust_list, sizeof(head)) != 0) return;
    pending = head.pending & ~(uintptr_t)1;
    entry = head.next & ~(uintptr_t)1;
    for (int n = 0; entry != me->robust_list && n < ROBUST_LIMIT; n++) {
        if (copy_from_user(&next, (const void *)entry, sizeof(next)) != 0) break;
        if (entry != pending) robust_death(me, entry + head.offset);
        entry = next & ~(uintptr_t)1;
    }
    if (pending) robust_death(me, pending + head.offset);
}

static void clear_child_tid(pcb_t *me, mm_struct_t *mm) {
    uint32_t zero = 0;

    if (!me->clear_child_tid) return;
    if (mm_poke(mm, me->clear_child_tid, &zero, sizeof(zero)) == 0)
        futex_wake(mm, me->clear_child_tid, 1, FUTEX_BITSET_MATCH_ANY, false);
    me->clear_child_tid = 0;
}

void futex_exit(pcb_t *me) {
    if (!me->mm) return;
    exit_robust_list(me);
    clear_child_tid(me, me->mm);
    me->robust_list = 0;
}

void futex_exit_mm(pcb_t *me, mm_struct_t *old_mm) {
    if (old_mm && old_mm->users > 1) clear_child_tid(me, old_mm);   /* the other users of the old image are waiting for this */
    me->clear_child_tid = 0;
    me->robust_list = 0;
}
