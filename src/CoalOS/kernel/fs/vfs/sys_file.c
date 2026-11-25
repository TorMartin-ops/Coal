/**
 * @file sys_file.c
 * @brief File descriptor table operations (open/read/write/close/dup/...).
 *
 * A descriptor slot owns one reference to a sys_file_t; operations take their
 * own reference while they run so a concurrent close cannot free the file.
 */
#include <kernel/fs/vfs/sys_file.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/process/process.h>
#include <kernel/sync/spinlock.h>
#include <kernel/lib/string.h>

sys_file_t *sys_file_ref(sys_file_t *sf) {
    __atomic_fetch_add(&sf->dups, 1, __ATOMIC_ACQ_REL);      /* a timer tick may switch tasks between a load and a store */
    return sf;
}

int sys_file_put(sys_file_t *sf) {
    if (__atomic_fetch_sub(&sf->dups, 1, __ATOMIC_ACQ_REL) > 0) return 0;
    int rc = vfs_close(sf->vfs_file);
    kfree(sf);
    return rc;
}

sys_file_t *sys_file_get(int fd) {
    pcb_t *p = get_current_process();
    if (!p || fd < 0 || fd >= MAX_FD) return NULL;
    struct files *files = p->files;
    uintptr_t fl = spinlock_acquire_irqsave(&files->lock);
    sys_file_t *sf = files->fd[fd];
    if (sf) sys_file_ref(sf);
    spinlock_release_irqrestore(&files->lock, fl);
    return sf;
}

/* Install sf in the lowest free slot at or above min; the caller's reference moves to the table. */
int sys_fd_install(sys_file_t *sf, int min, bool cloexec) {
    struct files *files = get_current_process()->files;
    uintptr_t fl = spinlock_acquire_irqsave(&files->lock);
    for (int fd = min; fd < MAX_FD; fd++) {
        if (!files->fd[fd]) {
            files->fd[fd] = sf;
            files->cloexec[fd / 32] = (files->cloexec[fd / 32] & ~(1u << (fd % 32))) | ((uint32_t)cloexec << (fd % 32));
            spinlock_release_irqrestore(&files->lock, fl);
            return fd;
        }
    }
    spinlock_release_irqrestore(&files->lock, fl);
    return -EMFILE;
}

static int fd_install(pcb_t *p, sys_file_t *sf) { (void)p; return sys_fd_install(sf, 0, false); }

void sys_fd_set_cloexec(int fd, bool on) {
    struct files *files = get_current_process()->files;
    uintptr_t fl = spinlock_acquire_irqsave(&files->lock);
    files->cloexec[fd / 32] = (files->cloexec[fd / 32] & ~(1u << (fd % 32))) | ((uint32_t)on << (fd % 32));
    spinlock_release_irqrestore(&files->lock, fl);
}

bool sys_fd_cloexec(int fd) {
    struct files *files = get_current_process()->files;
    return (__atomic_load_n(&files->cloexec[fd / 32], __ATOMIC_ACQUIRE) >> (fd % 32)) & 1;
}

int sys_open(const char *path, int flags, int mode) {
    pcb_t *p = get_current_process();
    if (!p || !path) return -EFAULT;
    sys_file_t *sf = kmalloc(sizeof(*sf));
    if (!sf) return -ENOMEM;
    sf->dups = 0;
    sf->flags = flags;
    int rc = vfs_open(path, flags, (mode_t)mode, &sf->vfs_file);
    if (rc < 0) { kfree(sf); return rc; }
    rc = fd_install(p, sf);
    if (rc < 0) sys_file_put(sf);
    return rc;
}

int sys_close(int fd) {
    pcb_t *p = get_current_process();
    if (!p || fd < 0 || fd >= MAX_FD) return -EBADF;
    struct files *files = p->files;
    uintptr_t fl = spinlock_acquire_irqsave(&files->lock);
    sys_file_t *sf = files->fd[fd];
    files->fd[fd] = NULL;
    files->cloexec[fd / 32] &= ~(1u << (fd % 32));
    spinlock_release_irqrestore(&files->lock, fl);
    return sf ? sys_file_put(sf) : -EBADF;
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
off_t sys_lseek(int fd, off_t off, int whence) { WITH_FILE(fd, vfs_lseek(f, off, whence)); }
int sys_getdents64(int fd, void *buf, size_t count) { WITH_FILE(fd, vfs_getdents64(f, buf, count)); }
int sys_fstat(int fd, struct kstat *st) { WITH_FILE(fd, vfs_fstat(f, st)); }
int sys_fstatfs(int fd, struct kstatfs *st) { WITH_FILE(fd, vfs_fstatfs(f, st)); }

int sys_ioctl(int fd, uint32_t cmd, void *arg) { WITH_FILE(fd, vfs_ioctl(f, cmd, arg)); }

int sys_dup(int oldfd) {
    pcb_t *p = get_current_process();
    sys_file_t *sf = sys_file_get(oldfd);   /* this reference becomes the new slot's */
    if (!p || !sf) return -EBADF;
    int fd = fd_install(p, sf);
    if (fd < 0) sys_file_put(sf);
    return fd;
}

int sys_dup2(int oldfd, int newfd) {
    pcb_t *p = get_current_process();
    if (newfd < 0 || newfd >= MAX_FD) return -EBADF;
    sys_file_t *sf = sys_file_get(oldfd);
    if (!p || !sf) return -EBADF;
    if (oldfd == newfd) { sys_file_put(sf); return newfd; }
    struct files *files = p->files;
    uintptr_t fl = spinlock_acquire_irqsave(&files->lock);
    sys_file_t *old = files->fd[newfd];
    files->fd[newfd] = sf;
    files->cloexec[newfd / 32] &= ~(1u << (newfd % 32));
    spinlock_release_irqrestore(&files->lock, fl);
    if (old) sys_file_put(old);
    return newfd;
}

int sys_install_vnode(vfs_driver_t *drv, void *data, uint32_t type, int oflags) {
    pcb_t *p = get_current_process();
    sys_file_t *sf = kmalloc(sizeof(*sf));
    file_t *f = kmalloc(sizeof(*f));
    vnode_t *v = kmalloc(sizeof(*v));

    if (!p || !sf || !f || !v) { kfree(sf); kfree(f); kfree(v); return -ENOMEM; }
    memset(v, 0, sizeof(*v));
    v->data = data;
    v->fs_driver = drv;
    v->type = type;
    f->vnode = v;
    f->flags = oflags;
    f->offset = 0;
    sf->vfs_file = f;
    sf->flags = oflags;
    sf->dups = 0;
    int fd = fd_install(p, sf);
    if (fd < 0) { kfree(sf); kfree(f); kfree(v); }
    return fd;
}
