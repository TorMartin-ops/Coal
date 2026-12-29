/**
 * @file unix.c
 * @brief AF_UNIX sockets.
 *
 * One spinlock (unix_lock) guards every socket, queue and name; one wait queue wakes every sleeper, who re-checks
 * its condition. Nothing sleeps or allocates under the lock and no file is closed under it: messages are built
 * before it is taken and released after it is dropped.
 *
 * A socket is reference counted: by its descriptor, by the peer pointer of the socket it is connected to, and by
 * a listener's accept queue. Names live in the file system (an S_IFSOCK inode whose `sock` points here) or in a
 * list of abstract names.
 */
#define LOG_MODULE "unix"
#include <kernel/net/unix.h>
#include <kernel/net/net.h>
#include <kernel/cpu/linux_abi.h>
#include <kernel/net/socket.h>
#include <kernel/core/log.h>
#include <kernel/drivers/wait.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/uaccess.h>
#include <kernel/process/process.h>
#include <kernel/process/signal.h>
#include <kernel/lib/string.h>

#ifndef EPROTOTYPE
#define EPROTOTYPE 91
#endif
#define MSG_TRUNC_F    0x20
#define MSG_CTRUNC_F   0x08
#define MSG_WAITALL_F  0x100
#define MSG_OOB_F      0x01
#define SO_PASSCRED_N  16
#define SO_PEERCRED_N  17
#define SO_ACCEPTCONN_N 30
#define SO_PROTOCOL_N  38
#define SO_DOMAIN_N    39
#define SHUT_RD_F 0
#define SHUT_WR_F 1
#define SHUT_RDWR_F 2

#define DEFAULT_BUF    212992
#define MIN_BUF        4608
#define MAX_BUF        (4u << 20)
#define STREAM_CHUNK   32768
#define DGRAM_QLEN     10
#define SOMAXCONN_U    4096

struct umsg {
    struct umsg *next;
    size_t len, off;
    uint8_t *data;
    struct ucred cred;
    int nfiles;
    sys_file_t **files;
    uint8_t from[UNIX_ADDR_MAX];        /* sender's name, for datagrams */
    uint8_t from_len;
};

struct usock {
    int refs;
    uint8_t type;
    bool nonblock, bound, listening, connected, closed;
    bool shut_rd, shut_wr, passcred, reuse;
    int err;                            /* pending errno, reported once */
    uint8_t addr[UNIX_ADDR_MAX];
    uint8_t addr_len;                   /* 0: unbound; else including the family field */
    bool abstract;
    struct path bpath;                  /* the socket file, referenced while bound to the file system */
    struct usock *peer;                 /* connected peer, referenced */
    struct umsg *rxq, *rxq_tail;
    size_t rx_bytes;
    unsigned rx_count;
    uint32_t rcvbuf, sndbuf;
    uint32_t rcvtimeo_ms, sndtimeo_ms;
    struct usock **accq;                /* listener: established connections, referenced */
    unsigned acc_n, backlog;
    struct ucred peercred, owncred;     /* owncred: the process that created, connected or listened */
    struct usock *all_next;             /* abstract-name list link, only while hashed */
    struct usock *free_next;            /* link while waiting to be freed */
    unsigned acc_cap;
    /* Descriptor cycles (under unix_lock). inflight counts the references to this socket's open file held by queued
     * messages; while it is not 0 the socket is on the in-flight list. gc_host is the socket whose queue holds the one
     * such reference when inflight is 1 and that is known, else NULL. */
    unsigned inflight;
    struct usock *gc_next, *gc_prev, *gc_host;
    sys_file_t *gc_sf;                      /* the open file the queued references are to */
    bool pending;                           /* a connection in a listener's accept queue: no open file yet */
    struct usock *gc_stack, *gc_cnext;      /* collector scratch */
    unsigned gc_cnt;
    bool gc_cand, gc_live;
    uint32_t seq;                           /* readiness changes of this socket, for edge-triggered epoll (under unix_lock) */
};

static spinlock_t unix_lock;

/* A state change that can alter readiness: the socket's own and, for a connection, the peer's (it may become writable). */
static void touch(struct usock *u) { if (u) __atomic_fetch_add(&u->seq, 1, __ATOMIC_RELAXED); }
static void touch2(struct usock *u) { touch(u); if (u) touch(u->peer); }
static drv_waitq_t unix_wq;
static bool unix_ready;
static struct usock *abstract_names;
static unsigned autobind_next;
static vfs_driver_t unixfs;
static struct usock *inflight_socks;    /* the sockets with inflight != 0 */
static unsigned gc_dirty;               /* a socket in flight lost a holder and may be garbage now */

static void init_once(void) {
    if (!unix_ready) { spinlock_init(&unix_lock); unix_ready = true; }
}

static uintptr_t lock(void) { init_once(); return spinlock_acquire_irqsave(&unix_lock); }
static void unlock(uintptr_t fl) { spinlock_release_irqrestore(&unix_lock, fl); }

static struct usock *sock_from(sys_file_t *sf) {
    vnode_t *v = sf->vfs_file->vnode;

    return v->fs_driver == &unixfs ? v->data : NULL;
}

bool unix_is_socket(sys_file_t *sf) { return sock_from(sf) != NULL; }

/* The descriptors of message m enter (host's queue holds it now) or leave the queues: when it is queued, dequeued or
 * drained, or its descriptors are handed to a receiver. Keeps every socket's inflight count exact. */
static void inflight_add_locked(struct usock *host, struct umsg *m) {
    for (int i = 0; i < m->nfiles; i++) {
        struct usock *s = sock_from(m->files[i]);

        if (!s || s->inflight++) continue;
        s->gc_host = host;
        s->gc_sf = m->files[i];
        s->gc_prev = NULL;
        s->gc_next = inflight_socks;
        if (inflight_socks) inflight_socks->gc_prev = s;
        inflight_socks = s;
    }
}

static void inflight_del_locked(struct usock *host, struct umsg *m) {
    for (int i = 0; i < m->nfiles; i++) {
        struct usock *s = sock_from(m->files[i]);

        if (!s) continue;
        if (--s->inflight) {
            if (s->gc_host == host) s->gc_host = NULL;        /* the one left may be anywhere */
            continue;
        }
        s->gc_host = NULL;
        if (s->gc_prev) s->gc_prev->gc_next = s->gc_next; else inflight_socks = s->gc_next;
        if (s->gc_next) s->gc_next->gc_prev = s->gc_prev;
    }
}

static void inflight_del_all_locked(struct usock *host, struct umsg *m) {
    for (; m; m = m->next) inflight_del_locked(host, m);
}

static struct ucred my_cred(void) {
    pcb_t *p = get_current_process();

    return (struct ucred){ (int32_t)p->pid, p->uid[1], p->gid[1] };
}

//============================================================================
// Objects
//============================================================================

/* Releasing the descriptors of a message can close a socket whose queue holds more such messages, and so on to a
 * depth the sender chose. The outermost release on a task keeps a work list and the nested ones only add to it. */
struct release { struct umsg *head; };

static void msg_free(struct umsg *m) {
    pcb_t *p = get_current_process();
    struct release *outer = p ? p->unix_release : NULL, top;

    kfree(m->data);
    m->data = NULL;
    if (!m->nfiles || !p) {
        for (int i = 0; i < m->nfiles; i++) sys_file_put(m->files[i]);
        kfree(m->files);
        kfree(m);
        return;
    }
    if (outer) { m->next = outer->head; outer->head = m; return; }
    top.head = m;
    m->next = NULL;
    p->unix_release = &top;
    while (top.head) {
        m = top.head;
        top.head = m->next;
        for (int i = 0; i < m->nfiles; i++) sys_file_put(m->files[i]);
        kfree(m->files);
        kfree(m);
    }
    p->unix_release = NULL;
}

static void free_list(struct umsg *m) {
    while (m) { struct umsg *n = m->next; msg_free(m); m = n; }
}

static struct usock *usock_new(int type) {
    struct usock *u = kmalloc(sizeof(*u));

    if (!u) return NULL;
    memset(u, 0, sizeof(*u));
    u->refs = 1;
    u->type = (uint8_t)type;
    u->rcvbuf = u->sndbuf = DEFAULT_BUF;
    u->owncred = my_cred();
    return u;
}

static void usock_free(struct usock *u) {
    uintptr_t fl = lock();

    inflight_del_all_locked(u, u->rxq);         /* a connection never accepted keeps what the client sent */
    unlock(fl);
    free_list(u->rxq);
    kfree(u->accq);
    if (u->bpath.dentry) path_put(&u->bpath);
    kfree(u);
}

/* Drops a reference with the lock held; a socket that reaches zero is queued on *dead for reap(). */
static void deref_locked(struct usock *u, struct usock **dead) {
    if (u && --u->refs == 0) { u->free_next = *dead; *dead = u; }
}

static void reap(struct usock *dead) {
    while (dead) { struct usock *n = dead->free_next; usock_free(dead); dead = n; }
}

static void put_ref(struct usock *u) {
    struct usock *dead = NULL;
    uintptr_t fl;

    if (!u) return;
    fl = lock();
    deref_locked(u, &dead);
    unlock(fl);
    reap(dead);
}

static void unhash_locked(struct usock *u) {
    if (u->abstract && u->addr_len) {
        for (struct usock **pp = &abstract_names; *pp; pp = &(*pp)->all_next)
            if (*pp == u) { *pp = u->all_next; break; }
    }
    if (u->bpath.dentry && u->bpath.dentry->inode->sock == u) u->bpath.dentry->inode->sock = NULL;
}

static struct usock *find_abstract_locked(const uint8_t *a, size_t alen, int type) {
    for (struct usock *u = abstract_names; u; u = u->all_next)
        if (u->type == type && u->addr_len == alen && memcmp(u->addr, a, alen) == 0) return u;
    return NULL;
}

//============================================================================
// Addresses
//============================================================================

/* Normalises a struct sockaddr_un of len bytes: the stored form in norm (*nlen bytes), and for a file system name
 * the NUL-terminated path. */
static int parse_addr(const void *addr, size_t len, uint8_t *norm, size_t *nlen, bool *abs, char *path) {
    const uint8_t *a = addr;
    size_t plen, n = 0;

    if (!addr || len < 3 || len > UNIX_ADDR_MAX) return -EINVAL;
    if (a[0] != AF_UNIX || a[1] != 0) return -EINVAL;
    plen = len - 2;
    memcpy(norm, a, len);
    if (a[2] == 0) { *abs = true; *nlen = len; return 0; }
    *abs = false;
    while (n < plen && a[2 + n]) n++;
    memcpy(path, a + 2, n);
    path[n] = '\0';
    *nlen = n < UNIX_PATH_MAX ? 2 + n + 1 : 2 + n;
    norm[*nlen - 1] = n < UNIX_PATH_MAX ? 0 : norm[*nlen - 1];
    return 0;
}

//============================================================================
// Creation
//============================================================================

/* A descriptor and its open file, made ready before the socket they will carry exists or leaves its queue: the
 * commit cannot fail, so no failure can strand a socket that other sockets already point to. */
struct slot {
    sys_file_t *sf;
    int fd;
};

static int slot_prepare(struct slot *s, int flags) {
    s->sf = sys_file_alloc_vnode(&unixfs, S_IFSOCK, O_RDWR | (flags & O_NONBLOCK));
    if (!s->sf) return -ENOMEM;
    s->fd = sys_fd_reserve((flags & O_CLOEXEC) != 0);
    if (s->fd < 0) {
        sys_file_free_unused(s->sf);
        return s->fd;
    }
    return 0;
}

static void slot_discard(struct slot *s) {
    sys_fd_unreserve(s->fd);
    sys_file_free_unused(s->sf);
}

static int slot_commit(struct slot *s, struct usock *u) {
    s->sf->vfs_file->vnode->data = u;
    sys_fd_commit(s->fd, s->sf);
    return s->fd;
}

static bool valid_type(int kind) { return kind == SOCK_STREAM || kind == SOCK_DGRAM || kind == SOCK_SEQPACKET; }

int unix_create(int type_and_flags, int protocol) {
    int kind = type_and_flags & 0xF, flags = type_and_flags & (SOCK_NONBLOCK | SOCK_CLOEXEC);
    struct usock *u;
    struct slot s;
    int rc;

    if (type_and_flags & ~(0xF | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    if (!valid_type(kind)) return -ESOCKTNOSUPPORT;
    if (protocol) return -EPROTONOSUPPORT;
    rc = slot_prepare(&s, flags);
    if (rc) return rc;
    u = usock_new(kind);
    if (!u) { slot_discard(&s); return -ENOMEM; }
    u->nonblock = (flags & SOCK_NONBLOCK) != 0;
    return slot_commit(&s, u);
}

int unix_socketpair(int type_and_flags, int protocol, int fds[2]) {
    int kind = type_and_flags & 0xF, flags = type_and_flags & (SOCK_NONBLOCK | SOCK_CLOEXEC);
    struct usock *a, *b;
    struct slot sa, sb;
    uintptr_t fl;
    int rc;

    if (type_and_flags & ~(0xF | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    if (!valid_type(kind)) return -ESOCKTNOSUPPORT;
    if (protocol) return -EPROTONOSUPPORT;
    rc = slot_prepare(&sa, flags);
    if (rc) return rc;
    rc = slot_prepare(&sb, flags);
    if (rc) { slot_discard(&sa); return rc; }
    a = usock_new(kind);
    b = usock_new(kind);
    if (!a || !b) {
        if (a) usock_free(a);
        if (b) usock_free(b);
        slot_discard(&sb);
        slot_discard(&sa);
        return -ENOMEM;
    }
    a->nonblock = b->nonblock = (flags & SOCK_NONBLOCK) != 0;
    fl = lock();
    a->peer = b; b->peer = a;
    a->refs++; b->refs++;                       /* the peer pointers */
    a->connected = b->connected = true;
    touch(a); touch(b);
    a->peercred = b->owncred;
    b->peercred = a->owncred;
    unlock(fl);
    fds[0] = slot_commit(&sa, a);
    fds[1] = slot_commit(&sb, b);
    return 0;
}

//============================================================================
// Naming
//============================================================================

static int autobind(struct usock *u) {
    uintptr_t fl = lock();
    int rc = -ENOSPC;

    if (u->addr_len) { unlock(fl); return 0; }
    for (unsigned tries = 0; tries < 0x100000; tries++) {
        uint8_t a[UNIX_ADDR_MAX] = { AF_UNIX, 0, 0 };
        unsigned n = autobind_next++ & 0xfffff;

        for (int k = 0; k < 5; k++) a[3 + k] = (uint8_t)"0123456789abcdef"[(n >> (4 * (4 - k))) & 15];
        if (find_abstract_locked(a, 8, u->type)) continue;
        memcpy(u->addr, a, 8);
        u->addr_len = 8;
        u->abstract = true;
        u->bound = true;
        u->all_next = abstract_names;
        abstract_names = u;
        rc = 0;
        break;
    }
    unlock(fl);
    return rc;
}

int unix_bind(sys_file_t *sf, const void *addr, size_t len) {
    struct usock *u = sock_from(sf);
    uint8_t norm[UNIX_ADDR_MAX + 1];
    char *path = NULL;
    size_t nlen;
    bool abs;
    uintptr_t fl;
    int rc;

    if (!u) return -ENOTSOCK;
    if (len == 2 && ((const uint8_t *)addr)[0] == AF_UNIX) return autobind(u);
    path = kmalloc(UNIX_PATH_MAX + 1);
    if (!path) return -ENOMEM;
    rc = parse_addr(addr, len, norm, &nlen, &abs, path);
    if (rc) goto out;
    fl = lock();
    rc = u->addr_len ? -EINVAL : 0;
    unlock(fl);
    if (rc) goto out;
    if (abs) {
        fl = lock();
        if (u->addr_len) rc = -EINVAL;
        else if (find_abstract_locked(norm, nlen, u->type)) rc = -EADDRINUSE;
        else {
            memcpy(u->addr, norm, nlen);
            u->addr_len = (uint8_t)nlen;
            u->abstract = true;
            u->bound = true;
            u->all_next = abstract_names;
            abstract_names = u;
        }
        unlock(fl);
    } else {
        struct nameidata nd;

        rc = vfs_mknod_at(NULL, path, S_IFSOCK | 0777, 0);
        if (rc == -EEXIST) rc = -EADDRINUSE;
        if (rc) goto out;
        rc = vfs_walk(NULL, path, 0, &nd);
        if (rc) goto out;
        fl = lock();
        if (u->addr_len) rc = -EINVAL;
        else {
            memcpy(u->addr, norm, nlen);
            u->addr_len = (uint8_t)nlen;
            u->bound = true;
            u->bpath = nd.path;                 /* keeps the reference the walk took */
            nd.path.dentry->inode->sock = u;
            nd.path.dentry = NULL;
        }
        unlock(fl);
        if (nd.path.dentry) path_put(&nd.path);
    }
out:
    kfree(path);
    return rc;
}

/* The socket named by addr, referenced; checks type and (for files) write permission. */
static int resolve(struct usock *me, const void *addr, size_t len, struct usock **out) {
    uint8_t norm[UNIX_ADDR_MAX + 1];
    char *path = kmalloc(UNIX_PATH_MAX + 1);
    size_t nlen;
    bool abs;
    uintptr_t fl;
    struct usock *t = NULL;
    int rc;

    if (!path) return -ENOMEM;
    rc = parse_addr(addr, len, norm, &nlen, &abs, path);
    if (rc) goto out;
    if (abs) {
        fl = lock();
        t = find_abstract_locked(norm, nlen, me->type);
        if (t) t->refs++;
        unlock(fl);
        if (!t) rc = -ECONNREFUSED;
    } else {
        struct nameidata nd;

        rc = vfs_walk(NULL, path, LOOKUP_FOLLOW, &nd);
        if (rc) goto out;
        if (!S_ISSOCK(nd.path.dentry->inode->mode)) rc = -ECONNREFUSED;
        else rc = inode_permission(nd.path.dentry->inode, MAY_WRITE);
        if (!rc) {
            fl = lock();
            t = nd.path.dentry->inode->sock;
            if (t) t->refs++;
            unlock(fl);
            if (!t) rc = -ECONNREFUSED;
        }
        path_put(&nd.path);
    }
    if (!rc && t->type != me->type) { put_ref(t); rc = -EPROTOTYPE; t = NULL; }
    if (!rc) *out = t;
out:
    kfree(path);
    return rc;
}

//============================================================================
// Waiting
//============================================================================

struct deadline { bool timed; uint64_t end; };

static void dl_init(struct deadline *d, uint32_t ms) {
    d->timed = ms != 0;
    d->end = ms ? timer_uptime_ms() + ms : 0;
}

/* Sleeps on the queue with the lock held. -EINTR for a signal, -EAGAIN at the deadline. */
static int sleep_locked(const struct deadline *d) {
    uint64_t now;
    int rc;

    if (!d->timed) return drv_wait_locked(&unix_wq, &unix_lock);
    now = timer_uptime_ms();
    if (now >= d->end) return -EAGAIN;
    if (signal_pending()) return -EINTR;
    spinlock_release(&unix_lock);
    rc = drv_wait_timeout(&unix_wq, (uint32_t)(d->end - now));
    spinlock_acquire(&unix_lock);
    return rc;
}

static void wake(void) { drv_wake_all(&unix_wq); }

//============================================================================
// Connecting
//============================================================================

int unix_listen(sys_file_t *sf, int backlog) {
    struct usock *u = sock_from(sf);
    struct usock **q;
    uintptr_t fl;
    int rc = 0;

    if (!u) return -ENOTSOCK;
    if (u->type == SOCK_DGRAM) return -EOPNOTSUPP;
    if (backlog < 0) backlog = 0;
    if (backlog > SOMAXCONN_U) backlog = SOMAXCONN_U;
    q = kmalloc(sizeof(*q) * ((unsigned)backlog + 1));
    if (!q) return -ENOMEM;
    fl = lock();
    if (!u->addr_len || u->connected || u->closed) rc = -EINVAL;
    else {
        if (!u->accq || (unsigned)backlog + 1 > u->acc_cap) {
            if (u->acc_n) {                                  /* cannot shrink under a pending queue: keep it */
                u->backlog = u->acc_cap - 1 < (unsigned)backlog ? u->acc_cap - 1 : (unsigned)backlog;
            } else {
                struct usock **old = u->accq;

                u->accq = q;
                u->acc_cap = (unsigned)backlog + 1;
                q = old;
                u->backlog = (unsigned)backlog;
            }
        } else {
            u->backlog = (unsigned)backlog;
        }
        u->listening = true;
        u->owncred = my_cred();
    }
    unlock(fl);
    kfree(q);
    wake();
    return rc;
}

int unix_connect(sys_file_t *sf, const void *addr, size_t len) {
    struct usock *me = sock_from(sf), *t = NULL, *srv = NULL, *dead = NULL;
    const uint8_t *a = addr;
    struct deadline dl;
    uintptr_t fl;
    int rc;

    if (!me) return -ENOTSOCK;
    if (len >= 2 && a[0] == 0 && a[1] == 0 && me->type == SOCK_DGRAM) {          /* AF_UNSPEC: dissolve the association */
        fl = lock();
        deref_locked(me->peer, &dead);
        me->peer = NULL;
        me->connected = false;
        touch(me);
        unlock(fl);
        reap(dead);
        return 0;
    }
    rc = resolve(me, addr, len, &t);
    if (rc) return rc;
    if (me->type == SOCK_DGRAM) {
        fl = lock();
        deref_locked(me->peer, &dead);
        me->peer = t;                               /* the reference resolve() took */
        me->connected = true;
        touch(me);
        me->peercred = t->owncred;
        unlock(fl);
        reap(dead);
        return 0;
    }
    srv = usock_new(me->type);                      /* the server side of the connection */
    if (!srv) { put_ref(t); return -ENOMEM; }
    dl_init(&dl, 0);
    fl = lock();
    for (;;) {
        if (me->listening || me->connected) { rc = me->connected ? -EISCONN : -EINVAL; break; }
        if (!t->listening || t->closed) { rc = -ECONNREFUSED; break; }
        if (t->acc_n <= t->backlog) {
            me->peer = srv; srv->peer = me;
            srv->refs++; me->refs++;               /* the two peer pointers */
            me->connected = srv->connected = true;
            srv->peercred = my_cred();
            me->peercred = t->owncred;
            srv->owncred = t->owncred;
            memcpy(srv->addr, t->addr, sizeof(srv->addr));
            srv->addr_len = t->addr_len;
            srv->rcvbuf = t->rcvbuf;
            srv->sndbuf = t->sndbuf;
            t->accq[t->acc_n++] = srv;             /* the queue owns the creation reference */
            srv->pending = true;
            touch(t); touch(me);
            srv = NULL;
            rc = 0;
            break;
        }
        if (me->nonblock) { rc = -EAGAIN; break; }
        rc = sleep_locked(&dl);
        if (rc) break;
    }
    deref_locked(t, &dead);
    unlock(fl);
    reap(dead);
    wake();
    if (srv) usock_free(srv);
    return rc;
}

int unix_accept(sys_file_t *sf, int flags, void *addr, size_t *alen) {
    struct usock *u = sock_from(sf), *n = NULL;
    struct deadline dl;
    struct slot s;
    uintptr_t fl;
    int rc;

    if (!u) return -ENOTSOCK;
    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    rc = slot_prepare(&s, flags);                   /* before the connection leaves the queue: it stays queued on failure */
    if (rc) return rc;
    dl_init(&dl, u->rcvtimeo_ms);
    fl = lock();
    for (;;) {
        if (!u->listening) { rc = -EINVAL; break; }
        if (u->acc_n) {
            n = u->accq[0];
            memmove(u->accq, u->accq + 1, sizeof(*u->accq) * --u->acc_n);
            n->pending = false;
            break;
        }
        if (u->nonblock) { rc = -EAGAIN; break; }
        rc = sleep_locked(&dl);
        if (rc) break;
    }
    if (n) {
        n->nonblock = (flags & SOCK_NONBLOCK) != 0;
        if (addr && alen) {
            if (n->peer && n->peer->addr_len) { memcpy(addr, n->peer->addr, n->peer->addr_len); *alen = n->peer->addr_len; }
            else { ((uint8_t *)addr)[0] = AF_UNIX; ((uint8_t *)addr)[1] = 0; *alen = 2; }
        }
    }
    unlock(fl);
    wake();
    if (!n) { slot_discard(&s); return rc; }
    return slot_commit(&s, n);
}

int unix_getname(sys_file_t *sf, bool peer, void *addr, size_t *len) {
    struct usock *u = sock_from(sf), *src;
    uintptr_t fl;
    int rc = 0;

    if (!u) return -ENOTSOCK;
    fl = lock();
    src = peer ? u->peer : u;
    if (peer && !u->connected) rc = -ENOTCONN;
    else if (src && src->addr_len) { memcpy(addr, src->addr, src->addr_len); *len = src->addr_len; }
    else { ((uint8_t *)addr)[0] = AF_UNIX; ((uint8_t *)addr)[1] = 0; *len = 2; }
    unlock(fl);
    return rc;
}

int unix_shutdown(sys_file_t *sf, int how) {
    struct usock *u = sock_from(sf);
    uintptr_t fl;
    int rc = 0;

    if (!u) return -ENOTSOCK;
    if (how < SHUT_RD_F || how > SHUT_RDWR_F) return -EINVAL;
    fl = lock();
    {
        touch2(u);
        if (how != SHUT_WR_F) { u->shut_rd = true; if (u->peer && u->type != SOCK_DGRAM) u->peer->shut_wr = true; }
        if (how != SHUT_RD_F) { u->shut_wr = true; if (u->peer && u->type != SOCK_DGRAM) u->peer->shut_rd = true; }
    }
    unlock(fl);
    wake();
    return rc;
}

//============================================================================
// Data
//============================================================================

static bool rx_full(const struct usock *t, size_t add) {
    if (t->type != SOCK_STREAM) return t->rx_count >= DGRAM_QLEN || (t->rx_bytes && t->rx_bytes + add > t->rcvbuf);
    return t->rx_bytes >= t->rcvbuf;
}

static ssize_t usend(struct usock *u, const void *buf, size_t len, int flags, const void *addr, size_t alen, struct unix_ctl *ctl) {
    const uint8_t *p = buf;
    struct usock *t = NULL, *dead = NULL;
    size_t sent = 0;
    bool dont_wait, dgram = u->type == SOCK_DGRAM;
    struct deadline dl;
    uintptr_t fl;
    int rc = 0;

    if (flags & MSG_OOB_F) return -EOPNOTSUPP;
    dont_wait = (flags & MSG_DONTWAIT) || u->nonblock;
    if (addr) {
        if (!dgram) return u->connected ? -EISCONN : -EOPNOTSUPP;
        rc = resolve(u, addr, alen, &t);
        if (rc) return rc;
    } else if (dgram) {
        fl = lock();
        t = u->peer;
        if (t) t->refs++;
        rc = t ? 0 : u->connected ? -ECONNREFUSED : -ENOTCONN;
        unlock(fl);
        if (rc) return rc;
    }
    if ((dgram || u->type == SOCK_SEQPACKET) && len > u->sndbuf - 32) { put_ref(t); return -EMSGSIZE; }
    if (u->type == SOCK_STREAM && len == 0) {           /* Linux queues nothing: an empty message would read as end of file */
        fl = lock();
        t = u->peer;
        rc = !u->connected ? -ENOTCONN : (u->shut_wr || !t || t->closed || t->shut_rd) ? -EPIPE : 0;
        unlock(fl);
        if (rc == -EPIPE && !(flags & MSG_NOSIGNAL)) signal_send_thread(get_current_process(), SIGPIPE);
        return rc;
    }
    dl_init(&dl, u->sndtimeo_ms);
    do {
        size_t n = u->type == SOCK_STREAM ? (len - sent < STREAM_CHUNK ? len - sent : STREAM_CHUNK) : len;
        struct umsg *m = kmalloc(sizeof(*m));

        if (!m) { rc = sent ? 0 : -ENOMEM; break; }
        memset(m, 0, sizeof(*m));
        m->data = kmalloc(n ? n : 1);
        if (!m->data) { kfree(m); rc = sent ? 0 : -ENOMEM; break; }
        memcpy(m->data, p + sent, n);
        m->len = n;
        m->cred = ctl && ctl->has_cred ? ctl->cred : my_cred();
        if (ctl && ctl->nfiles && sent == 0) {          /* descriptors ride with the first chunk */
            m->files = kmalloc(sizeof(*m->files) * (size_t)ctl->nfiles);
            if (!m->files) { msg_free(m); rc = -ENOMEM; break; }
            memcpy(m->files, ctl->files, sizeof(*m->files) * (size_t)ctl->nfiles);
            m->nfiles = ctl->nfiles;
            ctl->nfiles = 0;                            /* the message owns the references now */
        }
        fl = lock();
        for (;;) {
            if (!dgram) {
                t = u->peer;
                if (!u->connected) { rc = -ENOTCONN; break; }
                if (u->shut_wr || !t || t->closed || t->shut_rd) { rc = -EPIPE; break; }
            } else if (t->closed || t->shut_rd) { rc = t->closed ? -ECONNREFUSED : 0; if (rc) break; }
            if (!rx_full(t, n)) break;
            if (dont_wait) { rc = -EAGAIN; break; }
            rc = sleep_locked(&dl);
            if (rc) break;
        }
        if (rc == 0) {
            if (dgram && u->addr_len) { memcpy(m->from, u->addr, u->addr_len); m->from_len = u->addr_len; }
            if (t->rxq_tail) t->rxq_tail->next = m; else t->rxq = m;
            t->rxq_tail = m;
            t->rx_bytes += n;
            t->rx_count++;
            touch(t); touch(u);
            inflight_add_locked(t, m);
            m = NULL;
        }
        unlock(fl);
        if (m) {
            if (ctl && m->nfiles) {                     /* hand the descriptors back: the caller releases them */
                memcpy(ctl->files, m->files, sizeof(*m->files) * (size_t)m->nfiles);
                ctl->nfiles = m->nfiles;
                m->nfiles = 0;
            }
            msg_free(m);
            if (rc == -EPIPE && !(flags & MSG_NOSIGNAL)) signal_send_thread(get_current_process(), SIGPIPE);
            if (sent) rc = 0;
            break;
        }
        wake();
        sent += n;
    } while (sent < len);
    if (t && dgram) {
        fl = lock();
        deref_locked(t, &dead);
        unlock(fl);
        reap(dead);
    }
    return rc && !sent ? rc : (ssize_t)sent;
}

/* Queues a finished message on `dead` (the caller frees it after unlocking). */
static void dequeue_locked(struct usock *u, struct umsg ***dead_tail) {
    struct umsg *m = u->rxq;

    u->rxq = m->next;
    if (!u->rxq) u->rxq_tail = NULL;
    u->rx_count--;
    inflight_del_locked(u, m);
    touch2(u);
    m->next = NULL;
    **dead_tail = m;
    *dead_tail = &m->next;
}

/* Copies stream bytes out of the queue; stops before a message that carries descriptors once something is read. */
static size_t stream_take(struct usock *u, uint8_t *out, size_t room, struct unix_ctl *ctl, bool peek, size_t have,
                          struct umsg ***dead_tail) {
    struct umsg *m = u->rxq;
    size_t total = 0;

    while (m && total < room) {
        size_t n = m->len - m->off;
        bool first = m->off == 0;

        if ((total || have) && first && m->nfiles) break;
        if (n > room - total) n = room - total;
        memcpy(out + total, m->data + m->off, n);
        total += n;
        if (ctl && (u->passcred || ctl->has_cred) && !ctl->has_cred) { ctl->cred = m->cred; ctl->has_cred = true; }
        if (ctl && first && m->nfiles && !peek) {
            inflight_del_locked(u, m);
            memcpy(ctl->files, m->files, sizeof(*m->files) * (size_t)m->nfiles);
            ctl->nfiles = m->nfiles;
            m->nfiles = 0;
        }
        if (peek) {
            if (n < m->len - m->off) break;
            m = m->next;
            continue;
        }
        m->off += n;
        u->rx_bytes -= n;
        touch2(u);
        if (m->off < m->len) break;
        dequeue_locked(u, dead_tail);
        m = u->rxq;
        if (ctl && ctl->nfiles) break;                  /* the descriptors belong to the bytes just read */
    }
    return total;
}

static ssize_t urecv(struct usock *u, void *buf, size_t len, int flags, void *addr, size_t *alen, struct unix_ctl *ctl, int *msg_flags) {
    uint8_t *out = buf;
    size_t got = 0, reported = 0;
    struct umsg *dead_list = NULL, **dead_tail = &dead_list;
    struct deadline dl;
    bool dont_wait, peek = (flags & MSG_PEEK) != 0, stream = u->type == SOCK_STREAM;
    uintptr_t fl;
    int rc = 0, mf = 0;

    if (flags & MSG_OOB_F) return -EOPNOTSUPP;
    if (alen) *alen = 0;
    if (msg_flags) *msg_flags = 0;
    if (u->type != SOCK_DGRAM && !u->connected && !u->shut_rd) return -ENOTCONN;
    if (stream && len == 0) return 0;
    dont_wait = (flags & MSG_DONTWAIT) || u->nonblock;
    dl_init(&dl, u->rcvtimeo_ms);
    fl = lock();
    for (;;) {
        if (u->rxq) {
            if (stream) {
                size_t n = stream_take(u, out + got, len - got, ctl, peek, got, &dead_tail);

                got += n;
                if (n == 0 || got >= len || !(flags & MSG_WAITALL_F) || (ctl && ctl->nfiles)) break;
            } else {
                struct umsg *m = u->rxq;
                size_t n = m->len < len ? m->len : len;

                memcpy(out, m->data, n);
                got = n;
                reported = m->len;
                if (m->len > len) mf |= MSG_TRUNC_F;
                if (addr && alen && m->from_len) { memcpy(addr, m->from, m->from_len); *alen = m->from_len; }
                if (ctl) {
                    if (u->passcred || ctl->has_cred) { ctl->cred = m->cred; ctl->has_cred = true; }
                    if (m->nfiles && !peek) {
                        inflight_del_locked(u, m);
                        memcpy(ctl->files, m->files, sizeof(*m->files) * (size_t)m->nfiles);
                        ctl->nfiles = m->nfiles;
                        m->nfiles = 0;
                    }
                }
                if (!peek) {
                    u->rx_bytes -= m->len;
                    dequeue_locked(u, &dead_tail);
                }
                break;
            }
        }
        if (u->err && !got) { rc = -u->err; u->err = 0; break; }
        if (u->shut_rd || u->closed) break;                     /* end of file */
        if (dont_wait) { if (!got) rc = -EAGAIN; break; }
        rc = sleep_locked(&dl);
        if (rc) { if (got) rc = 0; break; }
    }
    unlock(fl);
    free_list(dead_list);
    wake();
    if (msg_flags) *msg_flags = mf;
    if (rc) return rc;
    return (flags & MSG_TRUNC_F) && !stream ? (ssize_t)reported : (ssize_t)got;
}

ssize_t unix_send(sys_file_t *sf, const void *buf, size_t len, int flags, const void *addr, size_t alen, struct unix_ctl *ctl) {
    struct usock *u = sock_from(sf);

    return u ? usend(u, buf, len, flags, addr, alen, ctl) : -ENOTSOCK;
}

ssize_t unix_recv(sys_file_t *sf, void *buf, size_t len, int flags, void *addr, size_t *alen, struct unix_ctl *ctl, int *msg_flags) {
    struct usock *u = sock_from(sf);

    return u ? urecv(u, buf, len, flags, addr, alen, ctl, msg_flags) : -ENOTSOCK;
}

int unix_msg_limit(sys_file_t *sf, size_t *limit) {
    struct usock *u = sock_from(sf);

    if (!u) return -ENOTSOCK;
    *limit = u->type == SOCK_STREAM ? (size_t)-1 : u->sndbuf - 32;
    return 0;
}

void unix_ctl_release(struct unix_ctl *ctl) {
    for (int i = 0; i < ctl->nfiles; i++) sys_file_put(ctl->files[i]);
    ctl->nfiles = 0;
}

//============================================================================
// Options
//============================================================================

static uint32_t buf_size(int32_t v) {
    int64_t d = (int64_t)v * 2;

    return d < MIN_BUF ? MIN_BUF : d > MAX_BUF ? MAX_BUF : (uint32_t)d;
}

int unix_setopt(sys_file_t *sf, int level, int name, const void *val, size_t len) {
    struct usock *u = sock_from(sf);
    uintptr_t fl;
    int32_t v = 0;

    if (!u) return -ENOTSOCK;
    if (level != SOL_SOCKET) return -EOPNOTSUPP;
    if (name == SO_RCVTIMEO || name == SO_SNDTIMEO) {
        int64_t tv[2];
        int64_t ms;

        if (len < sizeof(tv)) return -EINVAL;
        memcpy(tv, val, sizeof(tv));
        if (tv[0] < 0 || tv[1] < 0 || tv[1] >= 1000000) return -EDOM;
        ms = tv[0] * 1000 + tv[1] / 1000;
        if (ms == 0 && (tv[0] || tv[1])) ms = 1;
        if (ms > 0xffffffffll) ms = 0xffffffffll;
        fl = lock();
        if (name == SO_RCVTIMEO) u->rcvtimeo_ms = (uint32_t)ms; else u->sndtimeo_ms = (uint32_t)ms;
        unlock(fl);
        return 0;
    }
    if (name == SO_LINGER) return len < 8 ? -EINVAL : 0;
    if (len < sizeof(v)) return -EINVAL;
    memcpy(&v, val, sizeof(v));
    fl = lock();
    switch (name) {
    case SO_REUSEADDR: u->reuse = v != 0; break;
    case SO_KEEPALIVE: break;
    case SO_PASSCRED_N: u->passcred = v != 0; break;
    case SO_SNDBUF: u->sndbuf = buf_size(v); break;
    case SO_RCVBUF: u->rcvbuf = buf_size(v); break;
    default:
        unlock(fl);
        return -ENOPROTOOPT;
    }
    unlock(fl);
    return 0;
}

int unix_getopt(sys_file_t *sf, int level, int name, void *val, size_t *len) {
    struct usock *u = sock_from(sf);
    uintptr_t fl;
    uint8_t tmp[16] = { 0 };
    size_t want = sizeof(int32_t);
    int32_t v = 0;

    if (!u) return -ENOTSOCK;
    if (level != SOL_SOCKET) return -EOPNOTSUPP;
    fl = lock();
    switch (name) {
    case SO_TYPE: v = u->type; break;
    case SO_ERROR: v = u->err; u->err = 0; break;
    case SO_REUSEADDR: v = u->reuse; break;
    case SO_KEEPALIVE: v = 0; break;
    case SO_PASSCRED_N: v = u->passcred; break;
    case SO_ACCEPTCONN_N: v = u->listening; break;
    case SO_DOMAIN_N: v = AF_UNIX; break;
    case SO_PROTOCOL_N: v = 0; break;
    case SO_SNDBUF: v = (int32_t)u->sndbuf; break;
    case SO_RCVBUF: v = (int32_t)u->rcvbuf; break;
    case SO_PEERCRED_N: {
        struct ucred c = u->connected ? u->peercred : (struct ucred){ 0, (uint32_t)-1, (uint32_t)-1 };

        memcpy(tmp, &c, sizeof(c));
        want = sizeof(c);
        break;
    }
    case SO_RCVTIMEO: case SO_SNDTIMEO: {
        uint32_t ms = name == SO_RCVTIMEO ? u->rcvtimeo_ms : u->sndtimeo_ms;
        int64_t tv[2] = { ms / 1000, (ms % 1000) * 1000 };

        memcpy(tmp, tv, sizeof(tv));
        want = sizeof(tv);
        break;
    }
    case SO_LINGER: want = 8; break;
    default:
        unlock(fl);
        return -ENOPROTOOPT;
    }
    unlock(fl);
    if (want == sizeof(int32_t) && name != SO_LINGER) memcpy(tmp, &v, sizeof(v));
    if (*len < want) want = *len;
    memcpy(val, tmp, want);
    *len = want;
    return 0;
}

//============================================================================
// Collection of descriptor cycles
//============================================================================

/* A socket that is only reachable through a message queued on a socket that is itself only reachable that way
 * (an SCM_RIGHTS cycle, or a socket sent over itself) keeps its descriptor alive forever. The collector finds such
 * sockets in the way Linux does, over the in-flight sockets only: a candidate is a socket whose open file is held only
 * by queued messages (inflight counts them, kept exact as messages are queued and leave the queues). Counting, for every
 * candidate, the references to it from the queues of candidates (a listener's queue includes those of the connections
 * waiting in its accept queue), a candidate with references left over is held from outside them and is live, and so
 * is every candidate in the queue of a live one. The messages queued on the rest are dropped, which releases the
 * descriptors and lets the sockets close.
 *
 * A pass costs the in-flight sockets plus the candidates' queues, and runs only when a socket in flight lost a holder
 * and nothing short shows it is still reachable (unix_put_ref): closing the descriptor of a socket that sits in the
 * queue of an open one, the common case, does not scan anything. */

static void gc_mark(struct usock *t, struct usock **stack) {
    if (t->gc_cand && !t->gc_live) { t->gc_live = true; t->gc_stack = *stack; *stack = t; }
}

/* Calls fn on every in-flight socket referenced from the queue of s and those of the connections waiting on it. */
static void gc_refs(struct usock *s, void (*fn)(struct usock *, struct usock **), struct usock **stack) {
    for (unsigned q = 0; q <= s->acc_n; q++) {
        struct usock *h = q ? s->accq[q - 1] : s;

        for (struct umsg *m = h->rxq; m; m = m->next)
            for (int i = 0; i < m->nfiles; i++) {
                struct usock *t = sock_from(m->files[i]);

                if (t) fn(t, stack);
            }
    }
}

static void gc_uncount(struct usock *t, struct usock **stack) {
    (void)stack;
    if (t->gc_cand) t->gc_cnt--;
}

static void gc_drain(struct usock *g, struct umsg **out) {
    struct umsg *m = g->rxq;

    if (!m) return;
    inflight_del_all_locked(g, m);
    g->rxq = g->rxq_tail = NULL;
    g->rx_bytes = 0;
    g->rx_count = 0;
    for (struct umsg *x = m;; x = x->next)
        if (!x->next) { x->next = *out; break; }
    *out = m;
}

static bool held_outside_queues(struct usock *u, sys_file_t *sf) {
    return (unsigned)(__atomic_load_n(&sf->dups, __ATOMIC_ACQUIRE) + 1) > u->inflight;
}

/* Whether u, in flight, is surely still reachable: some holder of its file is not a queued message, or its one queued
 * reference sits in the queue of a socket that is (up a short chain of such sockets) held by a descriptor. False when
 * it cannot tell cheaply: a pass decides. */
static bool gc_surely_live_locked(struct usock *u, sys_file_t *sf) {
    if (held_outside_queues(u, sf)) return true;
    for (unsigned steps = 0; steps < 64; steps++) {
        struct usock *h = u->gc_host;

        if (u->inflight != 1 || !h) return false;
        if (!h->inflight) return !h->closed && !h->pending;    /* an open file, and no queue holds it: a descriptor does */
        if (h->gc_sf && held_outside_queues(h, h->gc_sf)) return true;
        u = h;
    }
    return false;
}

bool unix_put_ref(sys_file_t *sf) {
    struct usock *u = sock_from(sf);
    uintptr_t fl = lock();                      /* the inflight counts, and sf stays alive until the last put is through */

    if (__atomic_fetch_sub(&sf->dups, 1, __ATOMIC_ACQ_REL) <= 0) { unlock(fl); return true; }
    if (u->inflight && !gc_surely_live_locked(u, sf)) gc_dirty = 1;
    unlock(fl);
    return false;
}

static int gc_running;

/* One pass. Returns whether it dropped any message (and so may have orphaned more sockets). */
static bool gc_pass(void) {
    struct usock *cands = NULL, *stack = NULL;
    struct umsg *garbage = NULL;

    uintptr_t fl = lock();                      /* interrupts off: a tick must not switch to a task that takes this lock */
    for (struct usock *u = inflight_socks; u; u = u->gc_next) {
        u->gc_live = false;
        u->gc_cand = !held_outside_queues(u, u->gc_sf);
        if (!u->gc_cand) continue;
        u->gc_cnt = u->inflight;
        u->gc_cnext = cands;
        cands = u;
    }
    for (struct usock *c = cands; c; c = c->gc_cnext) gc_refs(c, gc_uncount, NULL);
    for (struct usock *c = cands; c; c = c->gc_cnext)
        if (c->gc_cnt) gc_mark(c, &stack);      /* a reference from outside the candidates' queues */
    while (stack) {
        struct usock *s = stack;

        stack = s->gc_stack;
        gc_refs(s, gc_mark, &stack);
    }
    for (struct usock *c = cands; c; c = c->gc_cnext) {
        if (c->gc_live) continue;
        gc_drain(c, &garbage);
        for (unsigned i = 0; i < c->acc_n; i++) gc_drain(c->accq[i], &garbage);
    }
    for (struct usock *c = cands; c; c = c->gc_cnext) c->gc_cand = false;
    unlock(fl);
    if (garbage) { free_list(garbage); return true; }
    return false;
}

void unix_gc(void) {
    init_once();
    if (!__atomic_load_n(&gc_dirty, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&gc_running, 1, __ATOMIC_ACQUIRE)) return;      /* the running pass looks at gc_dirty again before it ends */
    for (;;) {
        while (__atomic_exchange_n(&gc_dirty, 0, __ATOMIC_ACQ_REL))
            if (gc_pass()) __atomic_store_n(&gc_dirty, 1, __ATOMIC_RELEASE);   /* freeing descriptors can leave more garbage */
        __atomic_store_n(&gc_running, 0, __ATOMIC_RELEASE);
        if (!__atomic_load_n(&gc_dirty, __ATOMIC_ACQUIRE) || __atomic_exchange_n(&gc_running, 1, __ATOMIC_ACQUIRE)) break;
    }
    wake();
}

//============================================================================
// The vnode
//============================================================================

static int unixfs_close(vnode_t *v) {
    struct usock *u = v->data, *peer, *dead = NULL;
    struct umsg *rx;
    struct usock **pending;
    unsigned npending;
    uintptr_t fl;
    bool unread;

    fl = lock();
    u->closed = true;
    unhash_locked(u);
    peer = u->peer;
    touch(u); touch(peer);
    u->peer = NULL;                                 /* u's reference on peer is dropped below */
    unread = u->rxq != NULL;
    rx = u->rxq;
    inflight_del_all_locked(u, rx);
    u->rxq = u->rxq_tail = NULL;
    u->rx_bytes = 0;
    u->rx_count = 0;
    if (peer && peer->peer == u) {
        peer->peer = NULL;                          /* the peer's reference on u */
        if (u->type != SOCK_DGRAM) {
            peer->shut_rd = peer->shut_wr = true;
            if (unread && !peer->err) peer->err = ECONNRESET;
        }
        deref_locked(u, &dead);
    }
    deref_locked(peer, &dead);
    pending = u->accq;
    npending = u->acc_n;
    u->accq = NULL;
    u->acc_n = 0;
    u->listening = false;
    for (unsigned i = 0; i < npending; i++) {        /* connections nobody accepted: reset the clients */
        struct usock *c = pending[i], *cl = c->peer;

        c->peer = NULL;
        c->closed = true;
        touch(cl);
        if (cl && cl->peer == c) {
            cl->peer = NULL;
            cl->shut_rd = cl->shut_wr = true;
            cl->err = ECONNRESET;
            deref_locked(c, &dead);                 /* the client's reference on the server side */
        }
        deref_locked(cl, &dead);                    /* the server side's reference on the client */
        deref_locked(c, &dead);                     /* the queue's reference */
    }
    deref_locked(u, &dead);                         /* the descriptor's */
    unlock(fl);
    free_list(rx);
    kfree(pending);
    reap(dead);
    wake();
    return 0;
}

static ssize_t unixfs_read(vnode_t *v, off_t pos, void *buf, size_t len) {
    (void)pos;
    if (!len) return 0;                         /* read, unlike recv, neither waits nor takes a datagram */
    return urecv(v->data, buf, len, 0, NULL, NULL, NULL, NULL);
}

static ssize_t unixfs_write(vnode_t *v, off_t pos, const void *buf, size_t len) {
    (void)pos;
    return usend(v->data, buf, len, 0, NULL, 0, NULL);
}

static int unixfs_getattr(vnode_t *v, struct kstat *st) {
    (void)v;
    st->st_mode = S_IFSOCK | 0777;
    st->st_nlink = 1;
    st->st_blksize = 4096;
    st->st_atime = st->st_mtime = st->st_ctime = vfs_time();
    return 0;
}

static void unixfs_set_nonblock(vnode_t *v, bool on) { ((struct usock *)v->data)->nonblock = on; }

/* Per socket: bumped under unix_lock by every change that can alter its readiness (data, connection, shutdown, close, peer reads). */
static uint64_t unixfs_poll_seq(vnode_t *v) { struct usock *u = v->data; return u ? __atomic_load_n(&u->seq, __ATOMIC_RELAXED) : 0; }

static uint32_t unixfs_poll(vnode_t *v) {
    struct usock *u = v->data;
    uint32_t ev = 0;
    uintptr_t fl = lock();

    if (u->err) ev |= POLLERR;
    if (u->listening) {
        if (u->acc_n) ev |= POLLIN;
        unlock(fl);
        return ev;
    }
    if (u->shut_rd && u->shut_wr) ev |= POLLHUP;
    if (u->shut_rd) ev |= POLLRDHUP | POLLIN;
    if (u->rxq) ev |= POLLIN;
    if (u->type != SOCK_DGRAM && !u->connected) ev |= POLLHUP;
    if (u->type == SOCK_DGRAM) {
        if (!u->peer || !rx_full(u->peer, 0)) ev |= POLLOUT;
    } else if (u->connected && u->peer && !u->shut_wr) {
        if (!rx_full(u->peer, 0)) ev |= POLLOUT;
    } else {
        ev |= POLLOUT;
    }
    unlock(fl);
    return ev;
}

static int unixfs_ioctl(vnode_t *v, uint32_t cmd, void *arg) {
    struct usock *u = v->data;
    int32_t val = 0;
    uintptr_t fl;

    switch (cmd) {
    case 0x5421:                                    /* FIONBIO */
        if (copy_from_user(&val, arg, sizeof(val)) != 0) return -EFAULT;
        u->nonblock = val != 0;
        return 0;
    case 0x541B:                                    /* FIONREAD / SIOCINQ */
        fl = lock();
        if (u->type == SOCK_STREAM) val = (int32_t)u->rx_bytes;
        else val = u->rxq ? (int32_t)u->rxq->len : 0;
        unlock(fl);
        return copy_to_user(arg, &val, sizeof(val)) ? -EFAULT : 0;
    case 0x5411:                                    /* SIOCOUTQ */
        fl = lock();
        val = u->peer ? (int32_t)u->peer->rx_bytes : 0;
        unlock(fl);
        return copy_to_user(arg, &val, sizeof(val)) ? -EFAULT : 0;
    }
    return net_if_ioctl(cmd, arg);                  /* any socket answers for the interfaces: glibc's if_nametoindex uses this kind */
}

static vfs_driver_t unixfs = {
    .fs_name = "sockfs",
    .magic = 0x534F434B,
    .close = unixfs_close,
    .read = unixfs_read,
    .write = unixfs_write,
    .getattr = unixfs_getattr,
    .ioctl = unixfs_ioctl,
    .set_nonblock = unixfs_set_nonblock,
    .poll = unixfs_poll,
    .poll_seq = unixfs_poll_seq,
};
