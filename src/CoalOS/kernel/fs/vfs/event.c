/**
 * @file event.c
 * @brief eventfd, timerfd, signalfd and epoll as vnodes of anonymous drivers.
 *
 * Each object has its own spinlock; blocked readers sleep on the object's wait queue (drv_wait_locked), and every
 * wake-up also wakes poll(2) and epoll_wait(2) sleepers (drv_wake_all). epoll keeps no wait entries on the files it
 * watches: epoll_wait scans the items whenever anything in the system wakes a poller, which costs O(items) per wake-up
 * but needs no hook in the drivers. An item remembers the open file, not a reference to it: when the descriptor
 * is closed or reused for another file the item silently goes away, as on Linux.
 */
#include <kernel/fs/vfs/event.h>
#include <kernel/fs/vfs/sys_file.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/cpu/linux_abi.h>
#include <kernel/drivers/timer/clock.h>
#include <kernel/drivers/timer/timer.h>
#include <kernel/drivers/wait.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/process/process.h>
#include <kernel/process/signal.h>
#include <kernel/lib/string.h>

#define NSEC 1000000000ull

static int install(vfs_driver_t *drv, void *obj, int oflags) {
    int fd = sys_install_vnode(drv, obj, S_IFREG, oflags);

    if (fd < 0) kfree(obj);
    return fd;
}

static int anon_getattr(vnode_t *v, struct kstat *st) {
    (void)v;
    st->st_mode = S_IFREG | 0600;
    st->st_nlink = 1;
    st->st_blksize = 4096;
    return 0;
}

static int anon_open(void *fs, const char *path, int flags, mode_t mode, vnode_t *v) {
    (void)fs; (void)path; (void)flags; (void)mode; (void)v;
    return -ENOENT;
}

/* ---- eventfd -------------------------------------------------------------------- */

struct eventfd {
    spinlock_t lock;
    uint64_t count;
    bool semaphore, nonblock;
    drv_waitq_t wait;
};

static ssize_t eventfd_read(vnode_t *v, off_t pos, void *buf, size_t len) {
    struct eventfd *e = v->data;
    int rc = 0;
    (void)pos;

    if (len < 8) return -EINVAL;
    uintptr_t f = spinlock_acquire_irqsave(&e->lock);
    while (!e->count && !rc)
        rc = e->nonblock ? -EAGAIN : drv_wait_locked(&e->wait, &e->lock);
    if (e->count) {
        uint64_t n = e->semaphore ? 1 : e->count;
        e->count -= n;
        memcpy(buf, &n, 8);
        rc = 8;
        drv_wake_all(&e->wait);
    }
    spinlock_release_irqrestore(&e->lock, f);
    return rc;
}

static ssize_t eventfd_write(vnode_t *v, off_t pos, const void *buf, size_t len) {
    struct eventfd *e = v->data;
    uint64_t n;
    int rc = 8;
    (void)pos;

    if (len < 8) return -EINVAL;
    memcpy(&n, buf, 8);
    if (n == ~0ull) return -EINVAL;
    uintptr_t f = spinlock_acquire_irqsave(&e->lock);
    while (e->count > ~0ull - 1 - n && rc == 8)         /* the sum must stay below 2^64 - 1 */
        if (e->nonblock) rc = -EAGAIN;
        else if (drv_wait_locked(&e->wait, &e->lock)) rc = -EINTR;
    if (rc == 8) {
        e->count += n;
        drv_wake_all(&e->wait);
    }
    spinlock_release_irqrestore(&e->lock, f);
    return rc;
}

static uint32_t eventfd_poll(vnode_t *v) {
    struct eventfd *e = v->data;
    uintptr_t f = spinlock_acquire_irqsave(&e->lock);
    uint32_t ev = (e->count ? POLLIN : 0) | (e->count < ~0ull - 1 ? POLLOUT : 0);

    spinlock_release_irqrestore(&e->lock, f);
    return ev;
}

static uint64_t eventfd_seq(vnode_t *v) { return __atomic_load_n(&((struct eventfd *)v->data)->wait.gen, __ATOMIC_RELAXED); }
static int eventfd_close(vnode_t *v) { kfree(v->data); return 0; }
static void eventfd_nonblock(vnode_t *v, bool on) { ((struct eventfd *)v->data)->nonblock = on; }

static vfs_driver_t eventfd_driver = {
    .fs_name = "eventfd", .open = anon_open, .close = eventfd_close, .read = eventfd_read, .write = eventfd_write,
    .getattr = anon_getattr, .poll = eventfd_poll, .poll_seq = eventfd_seq, .set_nonblock = eventfd_nonblock,
};

int sys_eventfd(uint32_t initval, bool semaphore, int oflags) {
    struct eventfd *e = kmalloc(sizeof(*e));

    if (!e) return -ENOMEM;
    memset(e, 0, sizeof(*e));
    spinlock_init(&e->lock);
    e->count = initval;
    e->semaphore = semaphore;
    e->nonblock = oflags & O_NONBLOCK;
    return install(&eventfd_driver, e, O_RDWR | (oflags & O_NONBLOCK));
}

/* ---- timerfd -------------------------------------------------------------------- */

struct timerfd {
    spinlock_t lock;
    struct ktimer timer;
    int clockid;
    uint64_t count;                 /* expirations not read yet */
    uint64_t next_ns, interval_ns;  /* on CLOCK_MONOTONIC; next_ns == 0: disarmed */
    bool nonblock;
    drv_waitq_t wait;
};

static uint64_t tfd_now(void) { return clock_monotonic_ns(); }

static void tfd_arm(struct timerfd *t, uint64_t now) {
    uint64_t left = t->next_ns > now ? t->next_ns - now : 0;

    timer_add(&t->timer, (uint32_t)((left + 999999) / 1000000 ? (left + 999999) / 1000000 : 1));
}

static void tfd_fire(struct ktimer *kt) {
    struct timerfd *t = container_of(kt, struct timerfd, timer);
    uintptr_t f = spinlock_acquire_irqsave(&t->lock);
    uint64_t now = tfd_now();

    if (t->next_ns && now + 500000 >= t->next_ns) {
        t->count++;
        if (t->interval_ns) {
            uint64_t late = (now - t->next_ns) / t->interval_ns;      /* intervals that passed unseen */
            if (now < t->next_ns) late = 0;
            t->count += late;
            t->next_ns += (late + 1) * t->interval_ns;
            tfd_arm(t, now);
        } else {
            t->next_ns = 0;
        }
        drv_wake_all(&t->wait);
    } else if (t->next_ns) {
        tfd_arm(t, now);
    }
    spinlock_release_irqrestore(&t->lock, f);
}

static ssize_t timerfd_read(vnode_t *v, off_t pos, void *buf, size_t len) {
    struct timerfd *t = v->data;
    int rc = 0;
    (void)pos;

    if (len < 8) return -EINVAL;
    uintptr_t f = spinlock_acquire_irqsave(&t->lock);
    while (!t->count && !rc)
        rc = t->nonblock ? -EAGAIN : drv_wait_locked(&t->wait, &t->lock);
    if (t->count) {
        memcpy(buf, &t->count, 8);
        t->count = 0;
        rc = 8;
    }
    spinlock_release_irqrestore(&t->lock, f);
    return rc;
}

static uint32_t timerfd_poll(vnode_t *v) {
    struct timerfd *t = v->data;
    uintptr_t f = spinlock_acquire_irqsave(&t->lock);
    uint32_t ev = t->count ? POLLIN : 0;

    spinlock_release_irqrestore(&t->lock, f);
    return ev;
}

static uint64_t timerfd_seq(vnode_t *v) { return __atomic_load_n(&((struct timerfd *)v->data)->wait.gen, __ATOMIC_RELAXED); }

static int timerfd_close(vnode_t *v) {
    struct timerfd *t = v->data;

    timer_del(&t->timer);
    kfree(t);
    return 0;
}

static void timerfd_nonblock(vnode_t *v, bool on) { ((struct timerfd *)v->data)->nonblock = on; }

static vfs_driver_t timerfd_driver = {
    .fs_name = "timerfd", .open = anon_open, .close = timerfd_close, .read = timerfd_read, .getattr = anon_getattr,
    .poll = timerfd_poll, .poll_seq = timerfd_seq, .set_nonblock = timerfd_nonblock,
};

int sys_timerfd_create(int clockid, int oflags) {
    struct timerfd *t;

    if (clockid != CLOCK_REALTIME && clockid != CLOCK_MONOTONIC && clockid != 7 /* BOOTTIME */) return -EINVAL;
    if (!(t = kmalloc(sizeof(*t)))) return -ENOMEM;
    memset(t, 0, sizeof(*t));
    spinlock_init(&t->lock);
    t->timer.fn = tfd_fire;
    t->clockid = clockid;
    t->nonblock = oflags & O_NONBLOCK;
    return install(&timerfd_driver, t, O_RDWR | (oflags & O_NONBLOCK));
}

static struct timerfd *timerfd_of(int fd, sys_file_t **sf) {
    *sf = sys_file_get(fd);
    if (!*sf) return NULL;
    if ((*sf)->vfs_file->vnode->fs_driver != &timerfd_driver) { sys_file_put(*sf); *sf = NULL; return NULL; }
    return (*sf)->vfs_file->vnode->data;
}

static void tfd_remaining(struct timerfd *t, uint64_t *value, uint64_t *interval) {
    uint64_t now = tfd_now();

    *value = t->next_ns > now ? t->next_ns - now : (t->next_ns ? 1 : 0);
    *interval = t->interval_ns;
}

int sys_timerfd_settime(int fd, bool abs, uint64_t value_ns, uint64_t interval_ns, uint64_t *old_value, uint64_t *old_interval) {
    sys_file_t *sf;
    struct timerfd *t = timerfd_of(fd, &sf);

    if (!t) return sf ? -EINVAL : -EBADF;
    uintptr_t f = spinlock_acquire_irqsave(&t->lock);
    uint64_t now = tfd_now();

    tfd_remaining(t, old_value, old_interval);
    timer_del(&t->timer);
    t->count = 0;
    t->interval_ns = interval_ns;
    if (!value_ns) {
        t->next_ns = 0;
    } else {
        if (abs) {                                  /* a time on the timer's clock, here as an instant on the monotonic clock */
            uint64_t base = t->clockid == CLOCK_REALTIME ? clock_realtime_ns() : now;
            value_ns = value_ns > base ? now + (value_ns - base) : now;
        } else {
            value_ns += now;
        }
        t->next_ns = value_ns;
        tfd_arm(t, now);
    }
    spinlock_release_irqrestore(&t->lock, f);
    sys_file_put(sf);
    return 0;
}

int sys_timerfd_gettime(int fd, uint64_t *value, uint64_t *interval) {
    sys_file_t *sf;
    struct timerfd *t = timerfd_of(fd, &sf);

    if (!t) return sf ? -EINVAL : -EBADF;
    uintptr_t f = spinlock_acquire_irqsave(&t->lock);
    tfd_remaining(t, value, interval);
    spinlock_release_irqrestore(&t->lock, f);
    sys_file_put(sf);
    return 0;
}

/* ---- signalfd ------------------------------------------------------------------- */

struct signalfd { uint64_t mask; bool nonblock; uint64_t seen, seq; };   /* seen: the mask's pending signals at the last poll_seq */

static drv_waitq_t g_sigfd_wait;
static int g_sigfds;                                /* signalfds that exist */

void signal_fd_notify(void) {
    if (__atomic_load_n(&g_sigfds, __ATOMIC_ACQUIRE)) drv_wake_all(&g_sigfd_wait);
}

struct signalfd_siginfo { uint32_t signo; int32_t err, code; uint32_t pid, uid; int32_t fd; uint32_t tid, band, overrun, trapno;
                          int32_t status, intv; uint64_t ptr, utime, stime, addr; uint8_t pad[48]; };
_Static_assert(sizeof(struct signalfd_siginfo) == 128, "signalfd_siginfo is 128 bytes");

static uint64_t sigfd_ready(const struct signalfd *s) {
    pcb_t *p = get_current_process();

    return (__atomic_load_n(&p->pending_signals, __ATOMIC_ACQUIRE) | __atomic_load_n(&p->tg->shared_pending, __ATOMIC_ACQUIRE)) & s->mask;
}

static ssize_t signalfd_read(vnode_t *v, off_t pos, void *buf, size_t len) {
    struct signalfd *s = v->data;
    pcb_t *p = get_current_process();
    size_t done = 0;
    (void)pos;

    if (len < sizeof(struct signalfd_siginfo)) return -EINVAL;
    for (;;) {
        uintptr_t f = local_irq_save();
        uint64_t ready;
        while (done + sizeof(struct signalfd_siginfo) <= len && (ready = sigfd_ready(s))) {
            int sig = __builtin_ctzll(ready) + 1;
            if (!signal_claim(p, sig)) continue;
            __atomic_and_fetch(&s->seen, ~SIGBIT(sig), __ATOMIC_ACQ_REL);      /* consumed: its next arrival is a new edge */
            struct signalfd_siginfo si = { .signo = (uint32_t)sig };
            memcpy((char *)buf + done, &si, sizeof(si));
            done += sizeof(si);
        }
        int rc = 0;
        if (!done) rc = s->nonblock ? -EAGAIN : drv_wait(&g_sigfd_wait);
        local_irq_restore(f);
        if (done) return (ssize_t)done;
        if (rc) return rc;
    }
}

static uint32_t signalfd_poll(vnode_t *v) { return sigfd_ready(v->data) ? POLLIN : 0; }
/* Per signalfd: an edge is a signal in the mask that was not pending when the counter was last read. */
static uint64_t signalfd_seq(vnode_t *v) {
    struct signalfd *s = v->data;
    uint64_t now = sigfd_ready(s), before = __atomic_exchange_n(&s->seen, now, __ATOMIC_ACQ_REL);

    if (now & ~before) __atomic_fetch_add(&s->seq, 1, __ATOMIC_RELAXED);
    return __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
}
static int signalfd_close(vnode_t *v) { __atomic_fetch_sub(&g_sigfds, 1, __ATOMIC_ACQ_REL); kfree(v->data); return 0; }
static void signalfd_nonblock(vnode_t *v, bool on) { ((struct signalfd *)v->data)->nonblock = on; }

static vfs_driver_t signalfd_driver = {
    .fs_name = "signalfd", .open = anon_open, .close = signalfd_close, .read = signalfd_read, .getattr = anon_getattr,
    .poll = signalfd_poll, .poll_seq = signalfd_seq, .set_nonblock = signalfd_nonblock,
};

int sys_signalfd(int fd, uint64_t mask, int oflags) {
    struct signalfd *s;

    mask &= ~(SIGBIT(SIGKILL) | SIGBIT(SIGSTOP));
    if (fd >= 0) {
        sys_file_t *sf = sys_file_get(fd);
        if (!sf) return -EBADF;
        if (sf->vfs_file->vnode->fs_driver != &signalfd_driver) { sys_file_put(sf); return -EINVAL; }
        ((struct signalfd *)sf->vfs_file->vnode->data)->mask = mask;
        sys_file_put(sf);
        return fd;
    }
    if (!(s = kmalloc(sizeof(*s)))) return -ENOMEM;
    s->mask = mask;
    s->seen = s->seq = 0;
    s->nonblock = oflags & O_NONBLOCK;
    int r = install(&signalfd_driver, s, O_RDWR | (oflags & O_NONBLOCK));
    if (r >= 0) __atomic_fetch_add(&g_sigfds, 1, __ATOMIC_ACQ_REL);
    return r;
}

/* ---- epoll ------------------------------------------------------------------------ */

struct epitem {
    struct epitem *next;
    int fd;
    const file_t *file;             /* identifies the open file; no reference is held */
    struct epoll *sub;              /* the watched descriptor is an epoll set: referenced, for the loop check */
    uint32_t events, last;          /* last: the events seen at the previous scan, for edge triggering */
    uint64_t seq;                   /* the file's poll_seq at that scan: when it changed, everything ready counts as a new edge */
    uint64_t data;
    bool disabled;                  /* EPOLLONESHOT fired */
};

struct epoll { spinlock_t lock; struct epitem *items; int depth; int refs; struct epoll *gnext; };

#define EP_MAX_NESTS 4              /* epoll sets nested deeper than this, or in a loop, are refused (ELOOP), as on Linux */

static spinlock_t ep_graph_lock;    /* serialises the loop check with the insertion of an epoll-in-epoll item, and g_eps */
static bool ep_graph_ready;
static struct epoll *g_eps;         /* every open epoll set: the parents of a set are found by looking at their items */

static uintptr_t graph_lock(void) {
    if (!ep_graph_ready) { spinlock_init(&ep_graph_lock); ep_graph_ready = true; }
    return spinlock_acquire_irqsave(&ep_graph_lock);
}

/* The last reference of an epoll set (its file, or an item of another set that watches it) frees it. */
static void ep_put(struct epoll *ep) {
    if (__atomic_sub_fetch(&ep->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(ep);
}

static void item_free(struct epitem *it) {
    if (it->sub) ep_put(it->sub);
    kfree(it);
}

/* The number of epoll sets below `from` on its longest chain (0: it watches none), or -1 if `to` is among them (a loop) or the
 * walk gets too long. The graph lock is held. */
static int ep_down(struct epoll *from, const struct epoll *to, int *budget) {
    int most = 0;

    if (from == to || --*budget < 0) return -1;
    uintptr_t f = spinlock_acquire_irqsave(&from->lock);  /* parent before child, as epoll_poll takes them; no loops exist */
    for (struct epitem *it = from->items; it && most >= 0; it = it->next) {
        if (!it->sub) continue;
        int d = ep_down(it->sub, to, budget);
        most = d < 0 ? -1 : d + 1 > most ? d + 1 : most;
    }
    spinlock_release_irqrestore(&from->lock, f);
    return most;
}

static bool ep_watches(struct epoll *p, const struct epoll *child) {
    bool yes = false;
    uintptr_t f = spinlock_acquire_irqsave(&p->lock);
    for (struct epitem *it = p->items; it && !yes; it = it->next) yes = it->sub == child;
    spinlock_release_irqrestore(&p->lock, f);
    return yes;
}

/* The number of epoll sets above `ep` on its longest chain of watchers, or -1 if the walk gets too long. Graph lock held. */
static int ep_up(const struct epoll *ep, int *budget) {
    int most = 0;

    for (struct epoll *p = g_eps; p && most >= 0; p = p->gnext) {
        if (--*budget < 0) return -1;
        if (p == ep || !ep_watches(p, ep)) continue;
        int u = ep_up(p, budget);
        most = u < 0 ? -1 : u + 1 > most ? u + 1 : most;
    }
    return most;
}

static vfs_driver_t epoll_driver;

static struct epoll *epoll_of(sys_file_t *sf) {
    return sf->vfs_file->vnode->fs_driver == &epoll_driver ? sf->vfs_file->vnode->data : NULL;
}

/* The poll mask of an item, in epoll terms; 0 if the descriptor was closed or reused. NULL file: closed. */
static uint32_t item_events(const struct epitem *it, bool *gone) {
    sys_file_t *sf = sys_file_get(it->fd);
    uint32_t ev;

    if (!sf || sf->vfs_file != it->file) {
        if (sf) sys_file_put(sf);
        *gone = true;
        return 0;
    }
    ev = vfs_poll(sf->vfs_file);
    sys_file_put(sf);
    if (ev & POLLIN) ev |= EPOLLRDNORM;
    if (ev & POLLOUT) ev |= EPOLLWRNORM;
    if (ev & POLLHUP) ev |= EPOLLRDHUP;
    return ev;
}

static int epoll_scan_locked(struct epoll *ep, struct epoll_event *out, int max) {
    int n = 0;

    for (struct epitem **pp = &ep->items; *pp;) {
        struct epitem *it = *pp;
        bool gone = false;
        uint32_t ev = item_events(it, &gone);

        if (gone) { *pp = it->next; item_free(it); continue; }
        pp = &it->next;
        ev &= it->events | EPOLLERR | EPOLLHUP;
        if (it->disabled || n >= max) { if (it->events & EPOLLET) it->last = ev; continue; }
        uint64_t seq = 0;
        bool same = true;                           /* a file without a counter reports only bits that newly became set */

        if (it->events & EPOLLET) {
            sys_file_t *sf = sys_file_get(it->fd);

            if (sf && sf->vfs_file == it->file && sf->vfs_file->vnode->fs_driver->poll_seq) {
                seq = sf->vfs_file->vnode->fs_driver->poll_seq(sf->vfs_file->vnode);
                same = seq == it->seq;
            }
            if (sf) sys_file_put(sf);
        }
        uint32_t report = (it->events & EPOLLET) ? ev & ~(same ? it->last : 0) : ev;
        if (it->events & EPOLLET) it->last = ev, it->seq = seq;
        if (!report) continue;
        out[n++] = (struct epoll_event){ .events = ev, .data = it->data };
        if (it->events & EPOLLONESHOT) it->disabled = true;
    }
    return n;
}

static uint32_t epoll_poll(vnode_t *v) {
    struct epoll *ep = v->data;
    uint32_t r = 0;

    if (ep->depth > 4) return 0;                    /* epoll sets that watch each other */
    uintptr_t f = spinlock_acquire_irqsave(&ep->lock);
    ep->depth++;
    for (struct epitem *it = ep->items; it && !r; it = it->next) {
        bool gone = false;
        if (!it->disabled && (item_events(it, &gone) & (it->events | EPOLLERR | EPOLLHUP))) r = POLLIN;
    }
    ep->depth--;
    spinlock_release_irqrestore(&ep->lock, f);
    return r;
}

static int epoll_close(vnode_t *v) {
    struct epoll *ep = v->data;

    for (struct epitem *it = ep->items, *next; it; it = next) { next = it->next; item_free(it); }
    ep->items = NULL;
    uintptr_t gf = graph_lock();
    for (struct epoll **pp = &g_eps; *pp; pp = &(*pp)->gnext)
        if (*pp == ep) { *pp = ep->gnext; break; }
    spinlock_release_irqrestore(&ep_graph_lock, gf);
    ep_put(ep);                                     /* sets that watch this one may keep the (now empty) structure */
    return 0;
}

static vfs_driver_t epoll_driver = {
    .fs_name = "eventpoll", .open = anon_open, .close = epoll_close, .getattr = anon_getattr, .poll = epoll_poll,
};

int sys_epoll_create(void) {
    struct epoll *ep = kmalloc(sizeof(*ep));

    if (!ep) return -ENOMEM;
    memset(ep, 0, sizeof(*ep));
    spinlock_init(&ep->lock);
    ep->refs = 1;
    int fd = install(&epoll_driver, ep, O_RDWR);
    if (fd >= 0) {
        uintptr_t gf = graph_lock();
        ep->gnext = g_eps;
        g_eps = ep;
        spinlock_release_irqrestore(&ep_graph_lock, gf);
    }
    return fd;
}

int sys_epoll_ctl(int epfd, int op, int fd, const struct epoll_event *ev) {
    sys_file_t *esf = sys_file_get(epfd), *tsf;
    struct epoll *ep;
    int rc = 0;

    if (!esf) return -EBADF;
    if (!(tsf = sys_file_get(fd))) { sys_file_put(esf); return -EBADF; }
    ep = epoll_of(esf);
    if (!ep || esf == tsf || esf->vfs_file == tsf->vfs_file) rc = -EINVAL;
    else if (op != EPOLL_CTL_DEL && !tsf->vfs_file->vnode->fs_driver->poll) rc = -EPERM;   /* regular files cannot be watched */
    if (rc) goto out;

    struct epoll *sub = op == EPOLL_CTL_ADD ? epoll_of(tsf) : NULL;
    uintptr_t gf = 0;
    if (sub) {                                      /* an epoll set in an epoll set: no loops, no deep nesting */
        int budget = 1024, down, up;
        gf = graph_lock();
        down = ep_down(sub, ep, &budget);
        up = down < 0 ? -1 : ep_up(ep, &budget);
        if (down < 0 || up < 0 || up + 1 + down > EP_MAX_NESTS) {     /* sets on the longest chain through the new edge, minus one */
            spinlock_release_irqrestore(&ep_graph_lock, gf);
            rc = -ELOOP;
            goto out;
        }
    }
    uintptr_t f = spinlock_acquire_irqsave(&ep->lock);
    struct epitem **pp = &ep->items;
    while (*pp && !((*pp)->fd == fd && (*pp)->file == tsf->vfs_file)) pp = &(*pp)->next;
    struct epitem *it = *pp;

    if (op == EPOLL_CTL_ADD) {
        if (it) rc = -EEXIST;
        else if (!(it = kmalloc(sizeof(*it)))) rc = -ENOMEM;
        else {
            *it = (struct epitem){ .next = ep->items, .fd = fd, .file = tsf->vfs_file, .sub = sub,
                                   .events = ev->events | EPOLLERR | EPOLLHUP, .data = ev->data };
            if (sub) __atomic_add_fetch(&sub->refs, 1, __ATOMIC_ACQ_REL);
            ep->items = it;
        }
    } else if (!it) {
        rc = -ENOENT;
    } else if (op == EPOLL_CTL_DEL) {
        *pp = it->next;
        item_free(it);
    } else if (op == EPOLL_CTL_MOD) {
        it->events = ev->events | EPOLLERR | EPOLLHUP;
        it->data = ev->data;
        it->last = 0;
        it->disabled = false;
    } else {
        rc = -EINVAL;
    }
    spinlock_release_irqrestore(&ep->lock, f);
    if (sub) spinlock_release_irqrestore(&ep_graph_lock, gf);
out:
    sys_file_put(tsf);
    sys_file_put(esf);
    return rc;
}

int sys_epoll_scan(int epfd, struct epoll_event *out, int max) {
    sys_file_t *sf = sys_file_get(epfd);
    struct epoll *ep;
    int n;

    if (!sf) return -EBADF;
    if (!(ep = epoll_of(sf))) { sys_file_put(sf); return -EINVAL; }
    uintptr_t f = spinlock_acquire_irqsave(&ep->lock);
    n = epoll_scan_locked(ep, out, max);
    spinlock_release_irqrestore(&ep->lock, f);
    sys_file_put(sf);
    return n;
}
