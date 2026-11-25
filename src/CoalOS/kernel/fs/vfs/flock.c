/**
 * @file flock.c
 * @brief flock(2) locks, POSIX record locks and open file description locks on inodes.
 *
 * One spinlock guards every lock list and one wait queue wakes every sleeper when any lock goes away: lock
 * traffic is light and a woken sleeper simply re-checks. A POSIX request that would wait for a process that is
 * itself waiting (directly or through a chain) for the requester fails with EDEADLK.
 */
#include <kernel/fs/vfs/flock.h>
#include <kernel/fs/vfs/sys_file.h>
#include <kernel/drivers/wait.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/process/process.h>
#include <kernel/lib/string.h>

#define F_GETLK     5
#define F_SETLK     6
#define F_SETLKW    7
#define F_OFD_GETLK  36
#define F_OFD_SETLK  37
#define F_OFD_SETLKW 38

enum { FL_FLOCK, FL_POSIX, FL_OFD };

struct file_lock {
    struct file_lock *next;
    struct inode *ino;
    int kind, type;
    const void *owner;                          /* the open file (flock, OFD) or the descriptor table (POSIX) */
    int64_t start, end;                         /* inclusive */
    int32_t pid;
};

/* A POSIX locker that is asleep, and whose lock it waits for, for the deadlock check. */
struct waiter {
    struct waiter *next;
    const void *owner, *blocker;
};

static spinlock_t lock_lock;
static drv_waitq_t lock_wq;
static struct waiter *waiters;
static bool inited;

static void init_once(void) {
    if (!inited) { spinlock_init(&lock_lock); inited = true; }
}

static bool overlaps(const struct file_lock *a, int64_t start, int64_t end) { return a->start <= end && start <= a->end; }

/* The first lock that stops owner from taking [start, end] as type on ino. */
static struct file_lock *conflict(struct inode *ino, int kind, const void *owner, int type, int64_t start, int64_t end) {
    for (struct file_lock *l = ino->locks; l; l = l->next) {
        bool same_class = (kind == FL_FLOCK) == (l->kind == FL_FLOCK);

        if (!same_class || l->owner == owner || !overlaps(l, start, end)) continue;
        if (type == F_WRLCK || l->type == F_WRLCK) return l;
    }
    return NULL;
}

static void unlink_locked(struct inode *ino, struct file_lock *l) {
    for (struct file_lock **pp = &ino->locks; *pp; pp = &(*pp)->next)
        if (*pp == l) { *pp = l->next; break; }
}

/* Removes owner's locks of the given kind from [start, end], splitting those that stick out. Lock held. */
static int unlock_range(struct inode *ino, int kind, const void *owner, int64_t start, int64_t end) {
    struct file_lock *extra[2] = { NULL, NULL };

    for (struct file_lock *l = ino->locks, *next; l; l = next) {
        next = l->next;
        if (l->kind != kind || l->owner != owner || !overlaps(l, start, end)) continue;
        if (l->start < start) {
            struct file_lock *n = kmalloc(sizeof(*n));
            if (!n) return -ENOLCK;
            *n = *l;
            n->end = start - 1;
            n->next = ino->locks;
            ino->locks = n;
            extra[0] = n;
        }
        if (l->end > end) {
            struct file_lock *n = kmalloc(sizeof(*n));
            if (!n) return -ENOLCK;
            *n = *l;
            n->start = end + 1;
            n->next = ino->locks;
            ino->locks = n;
            extra[1] = n;
        }
        unlink_locked(ino, l);
        kfree(l);
    }
    (void)extra;
    return 0;
}

static bool would_deadlock(const void *me, const void *blocker) {
    for (int depth = 0; depth < 16; depth++) {
        struct waiter *w;

        if (blocker == me) return true;
        for (w = waiters; w && w->owner != blocker; w = w->next) { }
        if (!w) return false;
        blocker = w->blocker;
    }
    return true;
}

/* Takes the lock or waits for it. nowait: EAGAIN instead of sleeping. */
static int set_lock(struct inode *ino, int kind, const void *owner, int type, int64_t start, int64_t end, bool nowait) {
    struct file_lock *n = kmalloc(sizeof(*n)), *c;
    struct waiter w;
    pcb_t *me = get_current_process();
    uintptr_t fl;
    int rc = 0;

    if (!n) return -ENOLCK;
    n->ino = ino;
    n->kind = kind;
    n->type = type;
    n->owner = owner;
    n->start = start;
    n->end = end;
    n->pid = kind == FL_OFD ? -1 : (int32_t)me->pid;
    init_once();
    fl = spinlock_acquire_irqsave(&lock_lock);
    for (;;) {
        c = conflict(ino, kind, owner, type, start, end);
        if (!c) break;
        if (nowait) { rc = -EAGAIN; break; }
        if (kind == FL_POSIX && would_deadlock(owner, c->owner)) { rc = -EDEADLK; break; }
        w = (struct waiter){ waiters, owner, c->owner };
        waiters = &w;
        rc = drv_wait_locked(&lock_wq, &lock_lock);
        for (struct waiter **pp = &waiters; *pp; pp = &(*pp)->next)
            if (*pp == &w) { *pp = w.next; break; }
        if (rc < 0) break;
    }
    if (rc == 0) rc = unlock_range(ino, kind, owner, start, end);      /* replaces what the owner held there */
    if (rc == 0) { n->next = ino->locks; ino->locks = n; n = NULL; }
    drv_wake_all(&lock_wq);
    spinlock_release_irqrestore(&lock_lock, fl);
    kfree(n);
    return rc;
}

static int clear_range(struct inode *ino, int kind, const void *owner, int64_t start, int64_t end) {
    uintptr_t fl;
    int rc;

    init_once();
    fl = spinlock_acquire_irqsave(&lock_lock);
    rc = unlock_range(ino, kind, owner, start, end);
    drv_wake_all(&lock_wq);
    spinlock_release_irqrestore(&lock_lock, fl);
    return rc;
}

int locks_flock(file_t *f, int op) {
    struct inode *ino = f->vnode->inode;
    int type = op & ~LOCK_NB;

    if ((f->flags & O_PATH) || !ino) return -EBADF;
    if (type == LOCK_UN) return clear_range(ino, FL_FLOCK, f, 0, INT64_MAX);
    if (type != LOCK_SH && type != LOCK_EX) return -EINVAL;
    return set_lock(ino, FL_FLOCK, f, type == LOCK_SH ? F_RDLCK : F_WRLCK, 0, INT64_MAX, op & LOCK_NB);
}

int locks_fcntl(file_t *f, struct files_struct *owner_tab, unsigned cmd, struct flock64 *fl) {
    struct inode *ino = f->vnode->inode;
    bool ofd = cmd >= F_OFD_GETLK;
    int kind = ofd ? FL_OFD : FL_POSIX;
    const void *owner = ofd ? (const void *)f : (const void *)owner_tab;
    int64_t start, end, len = fl->l_len;
    struct kstat st;

    if ((f->flags & O_PATH) || !ino) return -EBADF;
    if (fl->l_type != F_RDLCK && fl->l_type != F_WRLCK && fl->l_type != F_UNLCK) return -EINVAL;
    if (ofd && fl->l_pid != 0) return -EINVAL;
    switch (fl->l_whence) {
    case SEEK_SET: start = fl->l_start; break;
    case SEEK_CUR: start = f->offset + fl->l_start; break;
    case SEEK_END:
        if (vfs_fstat(f, &st) < 0) return -EINVAL;
        start = st.st_size + fl->l_start;
        break;
    default: return -EINVAL;
    }
    if (len < 0) { start += len; end = start - len - 1; if (start < 0) return -EINVAL; }
    else end = len ? start + len - 1 : INT64_MAX;
    if (start < 0 || end < start) return -EINVAL;
    if (len > 0 && start + len < start) return -EOVERFLOW;

    if (cmd == F_GETLK || cmd == F_OFD_GETLK) {
        uintptr_t fl_irq;
        struct file_lock *c;

        init_once();
        fl_irq = spinlock_acquire_irqsave(&lock_lock);
        c = fl->l_type == F_UNLCK ? NULL : conflict(ino, kind, owner, fl->l_type, start, end);
        if (c) {
            fl->l_type = (int16_t)c->type;
            fl->l_whence = SEEK_SET;
            fl->l_start = c->start;
            fl->l_len = c->end == INT64_MAX ? 0 : c->end - c->start + 1;
            fl->l_pid = c->pid;
        } else {
            fl->l_type = F_UNLCK;
        }
        spinlock_release_irqrestore(&lock_lock, fl_irq);
        return 0;
    }
    if (fl->l_type == F_UNLCK) return clear_range(ino, kind, owner, start, end);
    if ((fl->l_type == F_RDLCK && (f->flags & O_ACCMODE) == O_WRONLY) ||
        (fl->l_type == F_WRLCK && (f->flags & O_ACCMODE) == O_RDONLY)) return -EBADF;
    return set_lock(ino, kind, owner, fl->l_type, start, end, cmd == F_SETLK || cmd == F_OFD_SETLK);
}

/* Removes every lock of the given owner on f's inode (kind < 0: both flock and OFD of that description). */
static void release(struct inode *ino, bool posix, const void *owner) {
    uintptr_t fl;

    init_once();
    fl = spinlock_acquire_irqsave(&lock_lock);
    for (struct file_lock *l = ino->locks, *next; l; l = next) {
        next = l->next;
        if (l->owner == owner && (l->kind == FL_POSIX) == posix) { unlink_locked(ino, l); kfree(l); }
    }
    drv_wake_all(&lock_wq);
    spinlock_release_irqrestore(&lock_lock, fl);
}

void locks_release_file(file_t *f) {
    struct inode *ino = f->vnode->inode;

    if (ino && ino->locks) release(ino, false, f);
}

void locks_release_posix(struct files_struct *owner, file_t *f) {
    struct inode *ino = f->vnode->inode;

    if (ino && ino->locks) release(ino, true, owner);
}
