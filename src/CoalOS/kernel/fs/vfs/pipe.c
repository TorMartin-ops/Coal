/**
 * @file pipe.c
 * @brief Anonymous pipes and named pipes (FIFOs): descriptors on kernel ring buffers.
 *
 * Each end is a vnode of the unmounted "pipefs" driver, so read, write, dup, fork and close work through the
 * usual descriptor layer. A ring holds 64 KiB (the Linux default) in 4 KiB pages that are allocated when first
 * written and given back when the ring drains. Writes of up to PIPE_BUF bytes are atomic. A spinlock guards the
 * ring; readers and writers sleep on its wait queue with the lock dropped.
 *
 * A FIFO inode keeps its ring while any end is open (inode->fifo, guarded by the inode lock); the last close
 * frees it, so a later open starts with an empty pipe, as on Linux.
 */
#include <kernel/fs/vfs/pipe.h>
#include <kernel/fs/vfs/sys_file.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/paging.h>
#include <kernel/process/process.h>
#include <kernel/process/scheduler.h>
#include <kernel/process/signal.h>
#include <kernel/lib/string.h>
#include <kernel/drivers/wait.h>
#include <kernel/memory/uaccess.h>

#define PIPE_PAGES  16
#define PIPE_SIZE   (PIPE_PAGES * PAGE_SIZE)
#define PIPE_BUF    4096u                   /* POSIX: writes up to this size are never interleaved */
#define FIONREAD    0x541B

struct pipe {
    spinlock_t  lock;
    uint8_t    *page[PIPE_PAGES];           /* the ring, one page per slot; NULL while unused */
    uint32_t    head, count;                /* read position, bytes stored */
    int         readers, writers;           /* open ends */
    uint32_t    ropens, wopens;             /* ends ever opened, for a FIFO open that waits for the other side */
    struct inode *ino;                      /* the FIFO inode, NULL for an anonymous pipe */
    drv_waitq_t wait;
};

/* An open end: the ring it reads from and the one it writes to (the same one for a read-write FIFO). */
struct pipe_end {
    struct pipe *p;
    bool rd, wr;
    bool nonblock;
};

static uint32_t room(const struct pipe *p) { return PIPE_SIZE - p->count; }

/* The ring is empty: restart at slot 0 and give the other pages back. */
static void drained(struct pipe *p) {
    p->head = 0;
    for (int i = 1; i < PIPE_PAGES; i++) {
        kfree(p->page[i]);
        p->page[i] = NULL;
    }
}

static ssize_t pipe_read(vnode_t *v, off_t pos, void *out, size_t len) {
    struct pipe_end *e = v->data;
    struct pipe *p = e->p;
    size_t done = 0;
    int rc = 0;
    uintptr_t fl;

    (void)pos;
    if (!e->rd) return -EBADF;
    fl = spinlock_acquire_irqsave(&p->lock);
    while (!p->count && !rc) {
        if (!p->writers) break;
        if (e->nonblock) rc = -EAGAIN;
        else rc = drv_wait_locked(&p->wait, &p->lock);
    }
    if (rc && p->count) rc = 0;                         /* data arrived together with the signal: take it */
    while (done < len && p->count) {
        uint32_t off = p->head % PAGE_SIZE;
        size_t n = MIN(MIN(len - done, p->count), PAGE_SIZE - off);

        memcpy((uint8_t *)out + done, p->page[p->head / PAGE_SIZE] + off, n);
        p->head = (p->head + n) % PIPE_SIZE;
        p->count -= n;
        done += n;
    }
    if (done) {
        if (!p->count) drained(p);
        drv_wake_all(&p->wait);
    }
    spinlock_release_irqrestore(&p->lock, fl);
    return done ? (ssize_t)done : rc;
}

static ssize_t pipe_write(vnode_t *v, off_t pos, const void *in, size_t len) {
    struct pipe_end *e = v->data;
    struct pipe *p = e->p;
    size_t done = 0, told = 0;                          /* told: bytes of this write the readers were woken for */
    int rc = 0;
    uintptr_t fl;

    (void)pos;
    if (!e->wr) return -EBADF;
    fl = spinlock_acquire_irqsave(&p->lock);
    while (done < len && !rc) {
        if (!p->readers) { rc = -EPIPE; break; }
        size_t need = len <= PIPE_BUF ? len : 1;        /* a small write waits for room for all of it */
        if (room(p) < need) {
            if (e->nonblock) { rc = -EAGAIN; break; }
            if (done > told) {                          /* let readers drain what this write put in; with nothing new, waking */
                drv_wake_all(&p->wait);                 /* would only wake the other waiting writers, which wake this one in */
                told = done;                            /* turn: a ping-pong that never leaves the kernel (and so keeps the */
            }                                           /* big kernel lock from a reader on another CPU) */
            rc = drv_wait_locked(&p->wait, &p->lock);
            continue;
        }
        uint32_t tail = (p->head + p->count) % PIPE_SIZE, off = tail % PAGE_SIZE;
        size_t n = MIN(MIN(len - done, room(p)), PAGE_SIZE - off);
        uint8_t **pg = &p->page[tail / PAGE_SIZE];

        if (!*pg && !(*pg = kmalloc(PAGE_SIZE))) { rc = -ENOMEM; break; }
        memcpy(*pg + off, (const uint8_t *)in + done, n);
        p->count += n;
        done += n;
    }
    if (done > told) drv_wake_all(&p->wait);
    spinlock_release_irqrestore(&p->lock, fl);
    if (rc == -EPIPE) signal_send_thread(get_current_process(), SIGPIPE);
    return done ? (ssize_t)done : rc;
}

static void ring_free(struct pipe *p) {
    for (int i = 0; i < PIPE_PAGES; i++) kfree(p->page[i]);
    kfree(p);
}

static int pipe_close(vnode_t *v) {
    struct pipe_end *e = v->data;
    struct pipe *p = e->p;
    struct inode *ino = p->ino;
    bool last;
    uintptr_t fl;

    if (ino) mutex_lock(&ino->lock);                    /* a concurrent open must not find a ring that is being freed */
    fl = spinlock_acquire_irqsave(&p->lock);
    if (e->rd) p->readers--;
    if (e->wr) p->writers--;
    last = !p->readers && !p->writers;
    drv_wake_all(&p->wait);
    spinlock_release_irqrestore(&p->lock, fl);
    if (ino) {
        if (last) ino->fifo = NULL;
        mutex_unlock(&ino->lock);
    }
    if (last) ring_free(p);
    kfree(e);
    return 0;
}

static int pipe_getattr(vnode_t *v, struct kstat *st) {
    st->st_mode = v->type | 0600;
    st->st_nlink = 1;
    st->st_blksize = PAGE_SIZE;
    return 0;
}

static void pipe_set_nonblock(vnode_t *v, bool on) {
    ((struct pipe_end *)v->data)->nonblock = on;
}

static uint32_t pipe_poll(vnode_t *v) {
    struct pipe_end *e = v->data;
    struct pipe *p = e->p;
    uint32_t ev = 0;
    uintptr_t fl = spinlock_acquire_irqsave(&p->lock);

    if (e->rd) {
        if (p->count) ev |= POLLIN;
        if (!p->writers && p->wopens) ev |= POLLHUP;
    }
    if (e->wr) ev |= !p->readers ? POLLERR : room(p) >= PIPE_BUF ? POLLOUT : 0;
    spinlock_release_irqrestore(&p->lock, fl);
    return ev;
}

static int pipe_ioctl(vnode_t *v, uint32_t cmd, void *arg) {
    struct pipe_end *e = v->data;
    int n;

    if (cmd != FIONREAD) return -ENOTTY;
    n = (int)e->p->count;
    return copy_to_user(arg, &n, sizeof(n)) ? -EFAULT : 0;
}

static int pipe_open_none(void *fs, const char *path, int flags, mode_t mode, vnode_t *v) {
    (void)fs; (void)path; (void)flags; (void)mode; (void)v;
    return -ENOENT;
}

static uint64_t pipe_poll_seq(vnode_t *v) {
    struct pipe_end *e = v->data;

    return e && e->p ? __atomic_load_n(&e->p->wait.gen, __ATOMIC_RELAXED) : 0;
}

static vfs_driver_t pipe_driver = {
    .fs_name = "pipefs",
    .magic = 0x50495045,                            /* PIPEFS_MAGIC */
    .open = pipe_open_none,
    .close = pipe_close,
    .read = pipe_read,
    .write = pipe_write,
    .getattr = pipe_getattr,
    .set_nonblock = pipe_set_nonblock,
    .poll = pipe_poll,
    .poll_seq = pipe_poll_seq,
    .ioctl = pipe_ioctl,
};

static struct pipe *new_ring(struct inode *ino) {
    struct pipe *p = kmalloc(sizeof(*p));

    if (!p) return NULL;
    memset(p, 0, sizeof(*p));
    spinlock_init(&p->lock);
    p->ino = ino;
    return p;
}

/* Registers an end on p and gives v its driver state. Takes the ring's lock itself. */
static int attach_end(struct pipe *p, int oflags, vnode_t *v) {
    struct pipe_end *e = kmalloc(sizeof(*e));
    int acc = oflags & O_ACCMODE;
    uintptr_t fl;

    if (!e) return -ENOMEM;
    *e = (struct pipe_end){ p, acc != O_WRONLY, acc != O_RDONLY, (oflags & O_NONBLOCK) != 0 };
    fl = spinlock_acquire_irqsave(&p->lock);
    if (e->rd) { p->readers++; p->ropens++; }
    if (e->wr) { p->writers++; p->wopens++; }
    drv_wake_all(&p->wait);
    spinlock_release_irqrestore(&p->lock, fl);
    v->data = e;
    v->fs_driver = &pipe_driver;
    v->type = S_IFIFO;
    return 0;
}

int sys_pipe(int fds[2], int flags) {
    struct pipe *p = new_ring(NULL);
    vnode_t v;
    int nb = flags & O_NONBLOCK, rc;

    if (!p) return -ENOMEM;
    memset(&v, 0, sizeof(v));
    fds[0] = fds[1] = -1;
    if ((rc = attach_end(p, O_RDONLY | nb, &v)) < 0) { kfree(p); return rc; }
    fds[0] = sys_install_vnode(&pipe_driver, v.data, S_IFIFO, O_RDONLY | nb);
    if (fds[0] < 0) { rc = fds[0]; pipe_close(&v); return rc; }
    if ((rc = attach_end(p, O_WRONLY | nb, &v)) == 0) fds[1] = sys_install_vnode(&pipe_driver, v.data, S_IFIFO, O_WRONLY | nb);
    if (rc == 0 && fds[1] < 0) { rc = fds[1]; pipe_close(&v); }
    if (rc < 0) { sys_close(fds[0]); return rc; }
    return 0;
}

int pipe_fifo_open(struct inode *i, int flags, vnode_t *v) {
    int acc = flags & O_ACCMODE, rc = 0;
    bool nb = flags & O_NONBLOCK;
    struct pipe *p;
    uint32_t seen;
    uintptr_t fl;

    mutex_lock(&i->lock);
    p = i->fifo;
    if (!p) {
        p = new_ring(i);
        if (!p) { mutex_unlock(&i->lock); return -ENOMEM; }
        i->fifo = p;
    }
    if (acc == O_WRONLY && nb && !p->readers) rc = -ENXIO;       /* nobody to talk to */
    else rc = attach_end(p, flags, v);
    if (rc < 0 && !p->readers && !p->writers) { i->fifo = NULL; kfree(p); }
    mutex_unlock(&i->lock);
    if (rc < 0 || nb || acc == O_RDWR) return rc;

    /* Block until the other side has opened. The ring cannot go away: this end holds it. */
    fl = spinlock_acquire_irqsave(&p->lock);
    seen = acc == O_RDONLY ? p->wopens : p->ropens;
    while (rc == 0 && (acc == O_RDONLY ? p->writers == 0 : p->readers == 0)) {
        if ((acc == O_RDONLY ? p->wopens : p->ropens) != seen) break;      /* it came and went */
        rc = drv_wait_locked(&p->wait, &p->lock);
    }
    spinlock_release_irqrestore(&p->lock, fl);
    if (rc < 0) { pipe_close(v); v->data = NULL; }
    return rc;
}
