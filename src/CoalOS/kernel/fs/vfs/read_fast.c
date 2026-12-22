/**
 * @file read_fast.c
 * @brief read(2) of cached file data without the big kernel lock (rules: syscall_fast.h).
 *
 * The data goes from the page cache straight to the user's buffer. The locks are those of the ordinary read, in the same order: the
 * file's position lock, then what the file system's read takes (the inode's mutex). So a read is as atomic against writes, truncates
 * and other reads of the same file as it is under the big kernel lock. A file that somebody else is busy with is read the ordinary way.
 */
#include <kernel/cpu/syscall_fast.h>
#include <kernel/cpu/linux_abi.h>
#include <kernel/memory/paging.h>
#include <kernel/process/process.h>

/* The regular file behind fd with a reference, or NULL. Sockets keep their own count of references (unix.c) and must not see this one. */
static sys_file_t *get_regular(struct files_struct *ft, uint64_t fd) {
    sys_file_t *sf = NULL;
    uintptr_t fl = spinlock_acquire_irqsave(&ft->lock);

    if (fd < ft->size && (sf = ft->fd[fd])) {
        if (S_ISREG(sf->vfs_file->vnode->type)) sys_file_ref(sf);
        else sf = NULL;
    }
    spinlock_release_irqrestore(&ft->lock, fl);
    return sf;
}

/* Gives the reference back, unless it is the last one. */
static bool put_unless_last(sys_file_t *sf) {
    int n = __atomic_load_n(&sf->dups, __ATOMIC_RELAXED);

    while (n > 0)
        if (__atomic_compare_exchange_n(&sf->dups, &n, n - 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return true;
    return false;
}

long sc_read_fast(const isr_frame_t *r, struct fast_call *fc) {
    uintptr_t buf = r->rsi;
    size_t len = r->rdx;
    long rc = FAST_BACK;
    sys_file_t *sf;

    if (!len || buf < USER_SPACE_MIN || buf >= USER_SPACE_MAX || len > USER_SPACE_MAX - buf) return FAST_BACK;
    if (!(sf = get_regular(cpu_current()->process->files, (uint32_t)r->rdi))) return FAST_BACK;
    file_t *f = sf->vfs_file;
    vnode_t *v = f->vnode;

    if (!(f->flags & O_PATH) && (f->flags & O_ACCMODE) != O_WRONLY && v->fs_driver->read_fast && mutex_fast_lock(&f->pos_lock)) {
        rc = v->fs_driver->read_fast(v, f->offset, (void *)buf, len);
        if (rc > 0) f->offset += rc;
        mutex_fast_unlock(&f->pos_lock);
    }
    if (!put_unless_last(sf)) fc->put = sf;
    return rc;
}
