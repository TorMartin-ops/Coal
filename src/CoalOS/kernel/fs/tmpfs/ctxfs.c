/**
 * @file ctxfs.c
 * @brief /dev/ctxfs: lets a user-space agent (agentd) fill tmpfs files on demand ("lazy" files of a context mount).
 *
 * A lazy file has its final size and mode but no data. The first open() of it (tmpfs_open) puts a request on a ring
 * and sleeps; the agent reads the request from /dev/ctxfs, fetches and verifies the data, writes it back and says it
 * is done, which wakes the opener. stat and readdir never wait.
 *
 * Commands written by the agent (a byte stream: a text line, then for fill the payload; write(2) may deliver it in pieces):
 *   lazy <fd> <size> <token>\n          mark the tmpfs file open on <fd> as lazy with this size
 *   fill <token> <offset> <len>\n<len bytes>   store data in the file (size untouched)
 *   done <token> <errno>\n             0: the file is complete; else the open fails with that error (EIO, ESTALE ...)
 * Reading gives "<token>\n" lines, one per file somebody is waiting for.
 *
 * Root only (the device is 0666 in devfs, so the check is here). Tokens are chosen by the agent and index a table.
 */
#include <kernel/cpu/linux_abi.h>
#include <kernel/fs/devfs.h>
#include <kernel/fs/tmpfs.h>
#include <kernel/fs/vfs/sys_file.h>
#include <kernel/drivers/wait.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/process/process.h>
#include <kernel/sync/spinlock.h>
#include <kernel/sync/mutex.h>
#include <kernel/lib/string.h>

#define CTX_SLOTS 32768u
#define RING 1024u

static spinlock_t lock;
static int agents;                              /* open /dev/ctxfs descriptions (root only) */
static bool lock_ready;
static struct inode **slot;                     /* token -> inode (no reference; tmpfs_evict clears it) */
static uint32_t ring[RING], rhead, rtail;
static uint64_t seq;
static drv_waitq_t done_q;

static void ensure(void) {
    if (!lock_ready) { spinlock_init(&lock); lock_ready = true; }
}

static bool slot_table(void) {
    if (!slot) {
        slot = kmalloc(CTX_SLOTS * sizeof *slot);
        if (slot) memset(slot, 0, CTX_SLOTS * sizeof *slot);
    }
    return slot != NULL;
}

void ctxfs_forget(uint32_t token) {
    ensure();
    uintptr_t fl = spinlock_acquire_irqsave(&lock);
    if (slot && token && token < CTX_SLOTS) slot[token] = NULL;
    spinlock_release_irqrestore(&lock, fl);
}

/** Called by tmpfs_open for a lazy file. Returns 0 when the data is there, -EIO when the agent failed, -EINTR on a signal. */
int ctxfs_fetch(struct inode *i, uint32_t token, volatile uint8_t *state, volatile int *err) {
    ensure();
    uintptr_t fl = spinlock_acquire_irqsave(&lock);
    if (*state == 1 && !agents) { spinlock_release_irqrestore(&lock, fl); return -EIO; }     /* no agent to ask: fail, do not sleep */
    if (*state == 1) {                          /* nobody asked yet */
        if (((rhead + 1) % RING) == rtail) { spinlock_release_irqrestore(&lock, fl); return -EAGAIN; }
        *state = 2;
        ring[rhead] = token;
        rhead = (rhead + 1) % RING;
        seq++;
        drv_wake_all(&done_q);                  /* wakes poll(2) on /dev/ctxfs too */
    }
    while (*state == 2) {
        if (drv_wait_locked(&done_q, &lock)) { spinlock_release_irqrestore(&lock, fl); return -EINTR; }
    }
    int rc = *state == 3 ? 0 : -(*err ? *err : EIO);
    if (*state == 4) *state = 1;                /* failed: the next open asks again */
    spinlock_release_irqrestore(&lock, fl);
    return rc;
}

static ssize_t ctx_read(void *priv, void *buf, size_t len) {
    char *o = buf;
    size_t n = 0;
    uintptr_t fl = spinlock_acquire_irqsave(&lock);
    while (rtail != rhead && n + 12 <= len) {
        uint32_t t = ring[rtail];
        char tmp[12];
        int k = 0;
        rtail = (rtail + 1) % RING;
        do { tmp[k++] = (char)('0' + t % 10); t /= 10; } while (t);
        while (k) o[n++] = tmp[--k];
        o[n++] = '\n';
    }
    spinlock_release_irqrestore(&lock, fl);
    return (ssize_t)n;
}

static uint32_t ctx_poll(void *priv) {
    uintptr_t fl = spinlock_acquire_irqsave(&lock);
    uint32_t r = POLLOUT | (rtail != rhead ? POLLIN : 0);
    spinlock_release_irqrestore(&lock, fl);
    return r;
}

static uint64_t ctx_poll_seq(void *priv) { return seq; }

static uint64_t num(const char **p) {
    uint64_t v = 0;
    while (**p == ' ') (*p)++;
    while (**p >= '0' && **p <= '9') v = v * 10 + (uint64_t)(*(*p)++ - '0');
    return v;
}

/* The write path is a byte stream: write(2) reaches the driver in pieces of a page, so a command line and the payload of a fill
 * may arrive over several calls. State: reading the header line, or consuming `remain` payload bytes of a fill. */
static mutex_t wmx;
static char head[96];
static size_t hl;
static struct inode *fill_ino;                  /* referenced while a fill's payload is being consumed */
static uint64_t fill_off, remain;

static void reset_write(void) {
    if (fill_ino) { iput(fill_ino); fill_ino = NULL; }
    hl = 0;
    remain = 0;
}

static int command(void) {
    const char *p = head;

    head[hl] = 0;
    if (!strncmp(p, "lazy ", 5)) {
        p += 5;
        int fd = (int)num(&p);
        int64_t size = (int64_t)num(&p);
        uint32_t token = (uint32_t)num(&p);
        if (!token || token >= CTX_SLOTS) return -EINVAL;
        sys_file_t *sf = sys_file_get(fd);
        if (!sf) return -EBADF;
        struct inode *i = sf->vfs_file && sf->vfs_file->vnode ? sf->vfs_file->vnode->inode : NULL;
        int rc = i && S_ISREG(i->mode) ? tmpfs_lazy_mark(i, token, size) : -EINVAL;
        if (rc == 0) {
            uintptr_t fl = spinlock_acquire_irqsave(&lock);
            if (slot_table()) slot[token] = i; else rc = -ENOMEM;
            spinlock_release_irqrestore(&lock, fl);
            if (rc) tmpfs_lazy_clear(i);
        }
        sys_file_put(sf);
        return rc;
    }
    if (!strncmp(p, "fill ", 5) || !strncmp(p, "done ", 5)) {
        bool fill = p[0] == 'f';
        p += 5;
        uint32_t token = (uint32_t)num(&p);
        uint64_t a = num(&p), b = fill ? num(&p) : 0;
        struct inode *i = NULL;
        if (token && token < CTX_SLOTS) {
            uintptr_t fl = spinlock_acquire_irqsave(&lock);
            if (slot && slot[token] && slot[token]->refs > 0) i = iget(slot[token]);
            spinlock_release_irqrestore(&lock, fl);
        }
        if (!i) return -ENOENT;
        if (fill) {
            fill_ino = i;                       /* the payload follows; the reference is dropped when it is consumed */
            fill_off = a;
            remain = b;
            if (!remain) { iput(fill_ino); fill_ino = NULL; }
            return 0;
        }
        uintptr_t fl = spinlock_acquire_irqsave(&lock);
        tmpfs_lazy_finish(i, (int)a);
        drv_wake_all(&done_q);
        spinlock_release_irqrestore(&lock, fl);
        iput(i);
        return 0;
    }
    return -EINVAL;
}

static ssize_t ctx_write(void *priv, const void *buf, size_t len) {
    const uint8_t *s = buf;
    size_t used = 0;
    int rc = 0;

    if (!cred_is_root(get_current_process())) return -EPERM;
    ensure();
    mutex_lock(&wmx);
    while (used < len && rc == 0) {
        if (remain) {
            size_t n = len - used < remain ? len - used : (size_t)remain;
            rc = tmpfs_lazy_fill(fill_ino, fill_off, s + used, n);
            if (rc) break;
            fill_off += n;
            remain -= n;
            used += n;
            if (!remain) { iput(fill_ino); fill_ino = NULL; }
            continue;
        }
        uint8_t c = s[used++];
        if (c != '\n') {
            if (hl >= sizeof head - 1) { rc = -EINVAL; break; }
            head[hl++] = (char)c;
            continue;
        }
        rc = command();
        hl = 0;
    }
    if (rc) reset_write();
    mutex_unlock(&wmx);
    return rc ? rc : (ssize_t)len;
}

static int ctx_open(void *priv) {
    if (!cred_is_root(get_current_process())) return -EPERM;
    ensure();
    uintptr_t fl = spinlock_acquire_irqsave(&lock);
    agents++;
    spinlock_release_irqrestore(&lock, fl);
    return 0;
}

/* The last agent went away (it exited, crashed or was killed): nobody will answer. Every open that waits fails with EIO and
 * the requests nobody read are dropped, so no task sleeps in open() for ever. */
static void ctx_close(void *priv) {
    uintptr_t fl = spinlock_acquire_irqsave(&lock);
    if (--agents <= 0) {
        agents = 0;
        rhead = rtail = 0;
        if (slot)
            for (uint32_t t = 1; t < CTX_SLOTS; t++)
                if (slot[t] && tmpfs_lazy_waiting(slot[t])) tmpfs_lazy_finish(slot[t], EIO);
        drv_wake_all(&done_q);
    }
    spinlock_release_irqrestore(&lock, fl);
    reset_write();
}

static const devfs_char_ops_t ctx_ops = { ctx_read, ctx_write, NULL, NULL, (10 << 8) | 251, ctx_poll, ctx_poll_seq, ctx_open, ctx_close, NULL };

int ctxfs_init(void) { ensure(); return devfs_register_char("ctxfs", &ctx_ops); }
