/**
 * @file sys_file.c
 * @brief File descriptor tables: lookup, install, close, dup and the close-on-exec bits.
 */
#include <kernel/fs/vfs/sys_file.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/fs/vfs/flock.h>
#include <kernel/net/unix.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/process/process.h>
#include <kernel/process/rlimit.h>
#include <kernel/lib/string.h>

#define FD_INITIAL 32u
#define FD_CAP     (1u << 20)               /* absolute ceiling; the rlimit is what normally stops a process */

sys_file_t *sys_file_ref(sys_file_t *sf) {
    __atomic_fetch_add(&sf->dups, 1, __ATOMIC_ACQ_REL);
    return sf;
}

int sys_file_put(sys_file_t *sf) {
    int rc;

    if (unix_is_socket(sf)) {                           /* the other holders may all be queued messages now */
        if (!unix_put_ref(sf)) return 0;
    } else if (__atomic_fetch_sub(&sf->dups, 1, __ATOMIC_ACQ_REL) > 0) {
        return 0;
    }
    rc = vfs_close(sf->vfs_file);
    kfree(sf);
    return rc;
}

/* ---- tables ----------------------------------------------------------------------- */

static unsigned words(unsigned n) { return (n + 63) / 64; }

struct files_struct *files_new(void) {
    struct files_struct *f = kmalloc(sizeof(*f));

    if (!f) return NULL;
    memset(f, 0, sizeof(*f));
    spinlock_init(&f->lock);
    f->refs = 1;
    f->size = FD_INITIAL;
    f->fd = kmalloc(FD_INITIAL * sizeof(*f->fd));
    f->cloexec = kmalloc(words(FD_INITIAL) * sizeof(uint64_t));
    f->resv = kmalloc(words(FD_INITIAL) * sizeof(uint64_t));
    if (!f->fd || !f->cloexec || !f->resv) { kfree(f->fd); kfree(f->cloexec); kfree(f->resv); kfree(f); return NULL; }
    memset(f->fd, 0, FD_INITIAL * sizeof(*f->fd));
    memset(f->cloexec, 0, words(FD_INITIAL) * sizeof(uint64_t));
    memset(f->resv, 0, words(FD_INITIAL) * sizeof(uint64_t));
    return f;
}

struct files_struct *files_get(struct files_struct *f) {
    __atomic_add_fetch(&f->refs, 1, __ATOMIC_ACQ_REL);
    return f;
}

void files_put(struct files_struct *f) {
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) != 0) return;
    for (unsigned i = 0; i < f->size; i++) {
        if (f->fd[i]) { locks_release_posix(f, f->fd[i]->vfs_file); sys_file_put(f->fd[i]); }
    }
    unix_gc();                                          /* closing may have orphaned sockets that only carry each other */
    kfree(f->fd);
    kfree(f->cloexec);
    kfree(f->resv);
    kfree(f);
}

struct files_struct *files_copy(struct files_struct *src) {
    struct files_struct *f;
    unsigned size;

    for (;;) {                                          /* allocate outside the lock, retry if the table grew meanwhile */
        uintptr_t fl = spinlock_acquire_irqsave(&src->lock);

        size = src->size;
        spinlock_release_irqrestore(&src->lock, fl);
        f = kmalloc(sizeof(*f));
        if (!f) return NULL;
        memset(f, 0, sizeof(*f));
        f->fd = kmalloc(size * sizeof(*f->fd));
        f->cloexec = kmalloc(words(size) * sizeof(uint64_t));
        f->resv = kmalloc(words(size) * sizeof(uint64_t));
        if (!f->fd || !f->cloexec || !f->resv) { kfree(f->fd); kfree(f->cloexec); kfree(f->resv); kfree(f); return NULL; }
        memset(f->resv, 0, words(size) * sizeof(uint64_t));      /* a reservation belongs to the thread that made it */
        fl = spinlock_acquire_irqsave(&src->lock);
        if (src->size == size) {
            spinlock_init(&f->lock);
            f->refs = 1;
            f->size = size;
            f->next = src->next;
            for (unsigned i = 0; i < size; i++) f->fd[i] = src->fd[i] ? sys_file_ref(src->fd[i]) : NULL;
            memcpy(f->cloexec, src->cloexec, words(size) * sizeof(uint64_t));
            spinlock_release_irqrestore(&src->lock, fl);
            return f;
        }
        spinlock_release_irqrestore(&src->lock, fl);
        kfree(f->fd);
        kfree(f->cloexec);
        kfree(f->resv);
        kfree(f);
    }
}

unsigned sys_fd_limit(void) {
    pcb_t *p = get_current_process();
    uint64_t lim = p ? p->tg->rlim[RL_NOFILE].cur : RLIM_INFINITY;

    return lim > FD_CAP ? FD_CAP : (unsigned)lim;
}

/* Makes room for slot fd; the new arrays are built outside the lock. */
static int grow(struct files_struct *f, unsigned fd) {
    for (;;) {
        uintptr_t fl = spinlock_acquire_irqsave(&f->lock);
        unsigned old = f->size;

        spinlock_release_irqrestore(&f->lock, fl);
        if (fd < old) return 0;
        unsigned size = old;
        while (size <= fd) size *= 2;
        sys_file_t **nfd = kmalloc(size * sizeof(*nfd));
        uint64_t *ncx = kmalloc(words(size) * sizeof(uint64_t));
        uint64_t *nrs = kmalloc(words(size) * sizeof(uint64_t));
        if (!nfd || !ncx || !nrs) { kfree(nfd); kfree(ncx); kfree(nrs); return -ENOMEM; }
        memset(nfd, 0, size * sizeof(*nfd));
        memset(ncx, 0, words(size) * sizeof(uint64_t));
        memset(nrs, 0, words(size) * sizeof(uint64_t));
        fl = spinlock_acquire_irqsave(&f->lock);
        if (f->size == old) {
            memcpy(nfd, f->fd, old * sizeof(*nfd));
            memcpy(ncx, f->cloexec, words(old) * sizeof(uint64_t));
            memcpy(nrs, f->resv, words(old) * sizeof(uint64_t));
            sys_file_t **ofd = f->fd;
            uint64_t *ocx = f->cloexec, *ors = f->resv;
            f->fd = nfd;
            f->cloexec = ncx;
            f->resv = nrs;
            f->size = size;
            spinlock_release_irqrestore(&f->lock, fl);
            kfree(ofd);
            kfree(ocx);
            kfree(ors);
            return 0;
        }
        spinlock_release_irqrestore(&f->lock, fl);      /* somebody else grew it: look again */
        kfree(nfd);
        kfree(ncx);
        kfree(nrs);
    }
}

static bool reserved(const struct files_struct *f, unsigned fd) { return f->resv[fd / 64] >> (fd % 64) & 1; }

/* Puts sf in the lowest free slot >= min; the caller's reference moves to the table. A NULL sf only reserves the slot. */
static int fd_install(struct files_struct *f, sys_file_t *sf, unsigned min, bool cloexec) {
    unsigned limit = sys_fd_limit();

    if (min >= limit) return -EMFILE;
    for (;;) {
        uintptr_t fl = spinlock_acquire_irqsave(&f->lock);
        unsigned fd = min > f->next ? min : f->next;

        while (fd < f->size && fd < limit && (f->fd[fd] || reserved(f, fd))) fd++;
        if (fd < f->size && fd < limit) {
            if (sf) f->fd[fd] = sf; else f->resv[fd / 64] |= 1ull << (fd % 64);
            if (cloexec) f->cloexec[fd / 64] |= 1ull << (fd % 64); else f->cloexec[fd / 64] &= ~(1ull << (fd % 64));
            if (min <= f->next) f->next = fd + 1;
            spinlock_release_irqrestore(&f->lock, fl);
            return (int)fd;
        }
        spinlock_release_irqrestore(&f->lock, fl);
        if (fd >= limit) return -EMFILE;
        int rc = grow(f, fd);
        if (rc < 0) return rc;
    }
}

sys_file_t *sys_file_get(int fd) {
    pcb_t *p = get_current_process();
    sys_file_t *sf = NULL;

    if (!p || fd < 0) return NULL;
    uintptr_t fl = spinlock_acquire_irqsave(&p->files->lock);
    if ((unsigned)fd < p->files->size && (sf = p->files->fd[fd])) sys_file_ref(sf);
    spinlock_release_irqrestore(&p->files->lock, fl);
    return sf;
}

int sys_install_file(file_t *f, int minfd, bool cloexec) {
    pcb_t *p = get_current_process();
    sys_file_t *sf = kmalloc(sizeof(*sf));
    int fd;

    if (!sf) { vfs_close(f); return -ENOMEM; }
    sf->vfs_file = f;
    sf->flags = (int)f->flags;
    sf->dups = 0;
    fd = fd_install(p->files, sf, (unsigned)minfd, cloexec);
    if (fd < 0) sys_file_put(sf);
    return fd;
}

int sys_install_vnode_cx(vfs_driver_t *drv, void *data, uint32_t type, int oflags, bool cloexec) {
    pcb_t *p = get_current_process();
    sys_file_t *sf = p ? sys_file_alloc_vnode(drv, type, oflags) : NULL;
    int fd;

    if (!sf) return -ENOMEM;
    sf->vfs_file->vnode->data = data;
    fd = fd_install(p->files, sf, 0, cloexec);
    if (fd < 0) sys_file_free_unused(sf);
    return fd;
}

int sys_install_vnode(vfs_driver_t *drv, void *data, uint32_t type, int oflags) {
    return sys_install_vnode_cx(drv, data, type, oflags, false);
}

int sys_fd_reserve(bool cloexec) { return fd_install(get_current_process()->files, NULL, 0, cloexec); }

void sys_fd_commit(int fd, sys_file_t *sf) {
    struct files_struct *f = get_current_process()->files;
    uintptr_t fl = spinlock_acquire_irqsave(&f->lock);

    f->resv[fd / 64] &= ~(1ull << (fd % 64));
    f->fd[fd] = sf;
    spinlock_release_irqrestore(&f->lock, fl);
}

void sys_fd_unreserve(int fd) {
    struct files_struct *f = get_current_process()->files;
    uintptr_t fl = spinlock_acquire_irqsave(&f->lock);

    f->resv[fd / 64] &= ~(1ull << (fd % 64));
    f->cloexec[fd / 64] &= ~(1ull << (fd % 64));
    if ((unsigned)fd < f->next) f->next = (unsigned)fd;
    spinlock_release_irqrestore(&f->lock, fl);
}

sys_file_t *sys_file_alloc_vnode(vfs_driver_t *drv, uint32_t type, int oflags) {
    sys_file_t *sf = kmalloc(sizeof(*sf));
    file_t *f = kmalloc(sizeof(*f));
    vnode_t *v = kmalloc(sizeof(*v));

    if (!sf || !f || !v) { kfree(sf); kfree(f); kfree(v); return NULL; }
    memset(v, 0, sizeof(*v));
    memset(f, 0, sizeof(*f));
    v->fs_driver = drv;
    v->type = type;
    f->vnode = v;
    f->flags = (uint32_t)oflags;
    sf->vfs_file = f;
    sf->flags = oflags;
    sf->dups = 0;
    return sf;
}

void sys_file_free_unused(sys_file_t *sf) {
    if (!sf) return;
    kfree(sf->vfs_file->vnode);
    kfree(sf->vfs_file);
    kfree(sf);
}

int sys_install_sfile(sys_file_t *sf, bool cloexec) {
    int fd = fd_install(get_current_process()->files, sf, 0, cloexec);

    if (fd < 0) sys_file_put(sf);
    return fd;
}

int sys_close(int fd) {
    pcb_t *p = get_current_process();
    struct files_struct *ft = p->files;
    sys_file_t *sf = NULL;
    uintptr_t fl;

    if (fd < 0) return -EBADF;
    fl = spinlock_acquire_irqsave(&ft->lock);
    if ((unsigned)fd < ft->size && (sf = ft->fd[fd])) {
        ft->fd[fd] = NULL;
        ft->cloexec[fd / 64] &= ~(1ull << (fd % 64));
        if ((unsigned)fd < ft->next) ft->next = (unsigned)fd;
    }
    spinlock_release_irqrestore(&ft->lock, fl);
    if (!sf) return -EBADF;
    locks_release_posix(ft, sf->vfs_file);              /* closing any descriptor of a file drops the process's record locks on it */
    {
        int rc = sys_file_put(sf);

        unix_gc();
        return rc;
    }
}

/* Run `call` on the file behind fd, holding a reference across it. */
#define WITH_FILE(fd, call) \
    sys_file_t *sf = sys_file_get(fd); \
    if (!sf) return -EBADF; \
    file_t *f = sf->vfs_file; \
    (void)f; \
    __typeof__(call) rc = (call); \
    sys_file_put(sf); \
    return rc

ssize_t sys_read(int fd, void *buf, size_t count) { WITH_FILE(fd, vfs_read(f, buf, count)); }
ssize_t sys_write(int fd, const void *buf, size_t count) { WITH_FILE(fd, vfs_write(f, buf, count)); }
int sys_fstat(int fd, struct kstat *st) { WITH_FILE(fd, vfs_fstat(f, st)); }
int sys_ioctl(int fd, uint32_t cmd, void *arg) { WITH_FILE(fd, vfs_ioctl(f, cmd, arg)); }

int sys_dupfd(int oldfd, int min, bool cloexec) {
    pcb_t *p = get_current_process();
    sys_file_t *sf = sys_file_get(oldfd);                   /* this reference becomes the new slot's */
    int fd;

    if (!sf) return -EBADF;
    if (min < 0 || (unsigned)min >= sys_fd_limit()) { sys_file_put(sf); return -EINVAL; }
    fd = fd_install(p->files, sf, (unsigned)min, cloexec);
    if (fd < 0) sys_file_put(sf);
    return fd;
}

unsigned sys_fd_list(int *out, unsigned max) {
    struct files_struct *ft = get_current_process()->files;
    uintptr_t fl = spinlock_acquire_irqsave(&ft->lock);
    unsigned n = 0;

    for (unsigned i = 0; i < ft->size && n < max; i++)
        if (ft->fd[i]) out[n++] = (int)i;
    spinlock_release_irqrestore(&ft->lock, fl);
    return n;
}

int sys_dup(int oldfd) {
    pcb_t *p = get_current_process();
    sys_file_t *sf = sys_file_get(oldfd);
    int fd;

    if (!sf) return -EBADF;
    fd = fd_install(p->files, sf, 0, false);
    if (fd < 0) sys_file_put(sf);
    return fd;
}

int sys_dup2(int oldfd, int newfd, bool cloexec) {
    pcb_t *p = get_current_process();
    struct files_struct *ft = p->files;
    sys_file_t *sf = sys_file_get(oldfd), *old;
    uintptr_t fl;
    int rc;

    if (!sf) return -EBADF;
    if (newfd < 0 || (unsigned)newfd >= sys_fd_limit()) { sys_file_put(sf); return -EBADF; }
    rc = grow(ft, (unsigned)newfd);
    if (rc < 0) { sys_file_put(sf); return rc; }
    fl = spinlock_acquire_irqsave(&ft->lock);
    old = ft->fd[newfd];
    if (!old && reserved(ft, (unsigned)newfd)) {                /* an open() or accept() of another thread is about to take it */
        spinlock_release_irqrestore(&ft->lock, fl);
        sys_file_put(sf);
        return -EBUSY;
    }
    ft->fd[newfd] = sf;
    if (cloexec) ft->cloexec[newfd / 64] |= 1ull << (newfd % 64); else ft->cloexec[newfd / 64] &= ~(1ull << (newfd % 64));
    spinlock_release_irqrestore(&ft->lock, fl);
    if (old) { locks_release_posix(ft, old->vfs_file); sys_file_put(old); unix_gc(); }
    return newfd;
}

bool sys_get_cloexec(int fd) {
    struct files_struct *ft = get_current_process()->files;
    bool on = false;
    uintptr_t fl = spinlock_acquire_irqsave(&ft->lock);

    if (fd >= 0 && (unsigned)fd < ft->size) on = ft->cloexec[fd / 64] >> (fd % 64) & 1;
    spinlock_release_irqrestore(&ft->lock, fl);
    return on;
}

/* Takes the lowest open descriptor in [*from, last] out of the table and moves *from past it; NULL when there is none. */
static sys_file_t *take_next(struct files_struct *ft, unsigned *from, unsigned last) {
    sys_file_t *sf = NULL;
    uintptr_t fl = spinlock_acquire_irqsave(&ft->lock);

    for (unsigned fd = *from; fd < ft->size && fd <= last; fd++) {
        if (!(sf = ft->fd[fd])) continue;
        ft->fd[fd] = NULL;
        ft->cloexec[fd / 64] &= ~(1ull << (fd % 64));
        if (fd < ft->next) ft->next = fd;
        *from = fd + 1;                                 /* at most ft->size: cannot wrap */
        break;
    }
    spinlock_release_irqrestore(&ft->lock, fl);
    return sf;
}

int sys_close_range(unsigned first, unsigned last, bool unshare, bool cloexec) {
    pcb_t *p = get_current_process();
    struct files_struct *ft = p->files;
    sys_file_t *sf;
    bool any = false;

    if (unshare && __atomic_load_n(&ft->refs, __ATOMIC_ACQUIRE) > 1) {
        if (!(ft = files_copy(p->files))) return -ENOMEM;
        files_put(p->files);
        p->files = ft;
    }
    if (cloexec) {
        uintptr_t fl = spinlock_acquire_irqsave(&ft->lock);

        for (unsigned fd = first; fd < ft->size && fd <= last; fd++)
            if (ft->fd[fd]) ft->cloexec[fd / 64] |= 1ull << (fd % 64);
        spinlock_release_irqrestore(&ft->lock, fl);
        return 0;
    }
    while ((sf = take_next(ft, &first, last))) {        /* one at a time: the last close of a file can sleep */
        locks_release_posix(ft, sf->vfs_file);
        sys_file_put(sf);                               /* its error is lost, as on Linux */
        any = true;
    }
    if (any) unix_gc();
    return 0;
}

void sys_set_cloexec(int fd, bool on) {
    struct files_struct *ft = get_current_process()->files;
    uintptr_t fl = spinlock_acquire_irqsave(&ft->lock);

    if (fd >= 0 && (unsigned)fd < ft->size) {
        if (on) ft->cloexec[fd / 64] |= 1ull << (fd % 64); else ft->cloexec[fd / 64] &= ~(1ull << (fd % 64));
    }
    spinlock_release_irqrestore(&ft->lock, fl);
}

void sys_close_on_exec(void) {
    struct files_struct *ft = get_current_process()->files;

    for (unsigned fd = 0; ; fd++) {
        bool close_it;
        uintptr_t fl = spinlock_acquire_irqsave(&ft->lock);

        if (fd >= ft->size) { spinlock_release_irqrestore(&ft->lock, fl); return; }
        close_it = ft->fd[fd] && (ft->cloexec[fd / 64] >> (fd % 64) & 1);
        spinlock_release_irqrestore(&ft->lock, fl);
        if (close_it) sys_close((int)fd);
    }
}
