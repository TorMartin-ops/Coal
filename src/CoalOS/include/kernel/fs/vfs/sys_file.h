/**
 * @file sys_file.h
 * @brief Per-process file descriptor tables on top of the VFS.
 *
 * A table (files_struct) is reference counted, so threads that share descriptors share one table. A slot owns
 * one reference to a sys_file_t; operations take their own while they run so a concurrent close cannot free the
 * file. The table grows on demand up to RLIMIT_NOFILE.
 *
 * Buffers are kernel pointers (the syscall layer copies from/to user space). Return values are >= 0 or -errno.
 */
#ifndef SYS_FILE_H
#define SYS_FILE_H

#include <kernel/core/types.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/sync/spinlock.h>

struct pcb;

/**
 * An open file description shared by every descriptor that duplicates it (dup, fork). `dups` counts the
 * references beyond the first, so a freshly zeroed structure holds exactly one reference.
 */
typedef struct sys_file {
    file_t *vfs_file;
    int     flags;
    int     dups;
} sys_file_t;

struct files_struct {
    spinlock_t  lock;
    int         refs;
    unsigned    size;                   /* slots allocated */
    unsigned    next;                   /* no free slot below this */
    sys_file_t **fd;
    uint64_t   *cloexec;                /* one bit per slot */
    uint64_t   *resv;                   /* slots promised to an operation that has not finished (sys_fd_reserve) */
};

struct files_struct *files_new(void);
struct files_struct *files_get(struct files_struct *f);
void files_put(struct files_struct *f);                 /* the last reference closes every descriptor */
struct files_struct *files_copy(struct files_struct *src);  /* fork: same open files, separate table */

/** Installs f as a new descriptor >= minfd (the file gets its own sys_file_t); closes f on error. */
int     sys_install_file(file_t *f, int minfd, bool cloexec);
/** Open file on a driver-private vnode (pipes, sockets): new descriptor in the current process, or -errno. */
int     sys_install_vnode(vfs_driver_t *drv, void *data, uint32_t type, int oflags);
/** Like sys_install_vnode() but the descriptor is close-on-exec when `cloexec`. */
int     sys_install_vnode_cx(vfs_driver_t *drv, void *data, uint32_t type, int oflags, bool cloexec);

/**
 * Two-step install for operations that must not fail after they have an irreversible effect (accept dequeues a
 * connection): sys_fd_reserve() takes the lowest free slot so that nothing else can, sys_fd_commit() fills it and
 * cannot fail, sys_fd_unreserve() gives it back. The slot looks free to every other operation until the commit.
 */
int     sys_fd_reserve(bool cloexec);
void    sys_fd_commit(int fd, sys_file_t *sf);
void    sys_fd_unreserve(int fd);
/** An open file on a vnode of `drv` whose data pointer the caller sets (and the file is not in any table yet). */
sys_file_t *sys_file_alloc_vnode(vfs_driver_t *drv, uint32_t type, int oflags);
/** Frees what sys_file_alloc_vnode() made when it was never given data or installed. */
void    sys_file_free_unused(sys_file_t *sf);

/** Installs an already referenced open file as a new descriptor; the reference moves into the table (or is dropped on error). */
int     sys_install_sfile(sys_file_t *sf, bool cloexec);

int     sys_close(int fd);
/** close_range(2): closes the open descriptors in [first, last], or only marks them close-on-exec; `unshare` gives the caller a table
 *  of its own first if another task shares it. The cost is that of the table's size, not of the range. */
int     sys_close_range(unsigned first, unsigned last, bool unshare, bool cloexec);
ssize_t sys_read(int fd, void *buf, size_t count);
ssize_t sys_write(int fd, const void *buf, size_t count);
int     sys_fstat(int fd, struct kstat *st);
int     sys_ioctl(int fd, uint32_t cmd, void *arg);
int     sys_dup(int oldfd);
/** The open descriptors of the caller, in order (at most max); returns how many. */
unsigned sys_fd_list(int *out, unsigned max);
/** dup2/dup3: newfd must be below RLIMIT_NOFILE. */
int     sys_dup2(int oldfd, int newfd, bool cloexec);
/** F_DUPFD: lowest free descriptor >= min. */
int     sys_dupfd(int oldfd, int min, bool cloexec);
/** Anonymous pipe: fds[0] reads what is written to fds[1]. flags: O_NONBLOCK. */
int     sys_pipe(int fds[2], int flags);

bool    sys_get_cloexec(int fd);
void    sys_set_cloexec(int fd, bool on);
void    sys_close_on_exec(void);                        /* execve */
unsigned sys_fd_limit(void);                            /* the soft RLIMIT_NOFILE of the caller */

/** Look up fd in the current process and take a reference; NULL if invalid. */
sys_file_t *sys_file_get(int fd);
/** Take an extra reference (fork, dup). */
sys_file_t *sys_file_ref(sys_file_t *sf);
/** Drop a reference; the last one closes the file. Returns the close status. */
int sys_file_put(sys_file_t *sf);

#endif /* SYS_FILE_H */
