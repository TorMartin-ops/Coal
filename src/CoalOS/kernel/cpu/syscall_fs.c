/**
 * @file syscall_fs.c
 * @brief File descriptor and file system system calls.
 *
 * Thin layer over sys_file.h / vfs.h: copies arguments across the user boundary, picks the directory a
 * relative name starts from (the working directory or a directory descriptor) and forwards. The VFS returns
 * negative Linux errno values.
 */

#include "syscall_internal.h"
#include <kernel/memory/kmalloc.h>
#include <kernel/fs/procfs.h>
#include <kernel/fs/devfs.h>
#include <kernel/process/scheduler.h>
#include <kernel/process/rlimit.h>
#include <kernel/lib/string.h>
#include <kernel/fs/vfs/fs_init.h>
#include <kernel/fs/vfs/flock.h>

#define IO_CHUNK    PAGE_SIZE
#define IO_BIG      65536u              /* bounce buffer of a large transfer, while memory is not short (io_buf) */
#define IOV_MAX     1024
#define F_DUPFD_CLOEXEC 1030
#define MAX_RW_COUNT    0x7ffff000ul    /* what Linux clamps a single read or write to */
#define AT_EMPTY_PATH   0x1000
#define F_GETLK         5
#define F_SETLK         6
#define F_SETLKW        7
#define F_OFD_GETLK     36
#define F_OFD_SETLK     37
#define F_OFD_SETLKW    38
#define FIOCLEX         0x5451
#define FIONCLEX        0x5450
#define FIONBIO         0x5421
#define FIONREAD        0x541B
#define UTIME_NOW       ((1l << 30) - 1)
#define UTIME_OMIT      ((1l << 30) - 2)

_Static_assert(sizeof(struct kstat) == 144 && sizeof(struct kstatfs) == 120, "x86_64 struct stat and statfs sizes");

/* Runs `call` on the file behind fd while holding a reference to it. */
#define WITH_FD(fd, call) do { \
        sys_file_t *sf_ = sys_file_get(fd); \
        file_t *f = sf_ ? sf_->vfs_file : NULL; \
        long r_; \
        if (!sf_) return -EBADF; \
        r_ = (long)(call); \
        sys_file_put(sf_); \
        return r_; \
    } while (0)

//============================================================================
// Names and the directory they start from
//============================================================================

/* The path at `u` in a PATH_MAX buffer (free with kfree). An empty path is ENOENT unless empty_ok. */
static int getname(uintptr_t u, bool empty_ok, char **out) {
    char *k = kmalloc(PATH_MAX_SYS);
    int rc;

    if (!k) return -ENOMEM;
    rc = copy_path_from_user((const char *)u, k, PATH_MAX_SYS);
    if (rc == -ENOENT && empty_ok) { k[0] = '\0'; rc = 0; }
    if (rc) { kfree(k); return rc; }
    if (!strcmp(k, "/dev/fd") || !strcmp(k, "/dev/fd/")) strcpy(k, "/proc/self/fd");        /* devfs has no symbolic links: /dev/fd is this one */
    *out = k;
    return 0;
}

struct base {
    sys_file_t *sf;
    const struct path *start;           /* NULL: the working directory */
};

/* A relative name starts at the directory descriptor; an absolute one ignores it, as Linux does. */
static int base_get(int dirfd, const char *name, struct base *b) {
    sys_file_t *sf;

    b->sf = NULL;
    b->start = NULL;
    if (name[0] == '/' || dirfd == AT_FDCWD) return 0;
    sf = sys_file_get(dirfd);
    if (!sf) return -EBADF;
    if (!sf->vfs_file->path.dentry || !d_is_dir(sf->vfs_file->path.dentry)) { sys_file_put(sf); return -ENOTDIR; }
    b->sf = sf;
    b->start = &sf->vfs_file->path;
    return 0;
}

static void base_put(struct base *b) { if (b->sf) sys_file_put(b->sf); }

static unsigned follow(unsigned atflags) { return atflags & AT_SYMLINK_NOFOLLOW ? 0 : LOOKUP_FOLLOW; }

//============================================================================
// Descriptors
//============================================================================

static long do_openat(int dirfd, uintptr_t upath, uint32_t flags, uint32_t mode) {
    struct base b;
    file_t *f;
    char *name;
    int rc = getname(upath, false, &name);

    if (rc) return rc;
    if ((flags & O_TMPFILE) == O_TMPFILE) rc = -EOPNOTSUPP;
    else if ((flags & O_CREAT) && (flags & O_DIRECTORY)) rc = -EINVAL;
    int nfd;

    if (!rc && procfs_fd_name(name, &nfd)) {         /* /dev/fd/N, /proc/self/fd/N: the file behind that descriptor, opened anew */
        kfree(name);
        return procfs_fd_reopen(nfd, flags, mode);
    }
    if (!rc && !(flags & O_NOFOLLOW)) procfs_follow_exe(name, PATH_MAX_SYS);
    if (!rc) rc = base_get(dirfd, name, &b);
    if (!rc) {
        rc = vfs_open_at(b.start, name, (int)(flags & ~(uint32_t)O_CLOEXEC), mode & 07777, &f);
        base_put(&b);
    }
    kfree(name);
    return rc ? rc : sys_install_file(f, 0, (flags & O_CLOEXEC) != 0);
}

long sc_open(uintptr_t path, uint32_t flags, uint32_t mode) { return do_openat(AT_FDCWD, path, flags, mode); }
long sc_openat(int dirfd, uintptr_t path, uint32_t flags, uint32_t mode) { return do_openat(dirfd, path, flags, mode); }
long sc_creat(uintptr_t path, uint32_t mode) { return sc_open(path, O_CREAT | O_WRONLY | O_TRUNC, mode); }

long sc_close(uint32_t fd) { return sys_close((int)fd); }

long sc_close_range(uint32_t first, uint32_t last, uint32_t flags) {
    enum { CLOSE_RANGE_UNSHARE = 2, CLOSE_RANGE_CLOEXEC = 4 };

    if (flags & ~(uint32_t)(CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC) || first > last) return -EINVAL;
    return sys_close_range(first, last, (flags & CLOSE_RANGE_UNSHARE) != 0, (flags & CLOSE_RANGE_CLOEXEC) != 0);
}

long sc_dup(uint32_t fd) { return sys_dup((int)fd); }

long sc_dup2(uint32_t oldfd, uint32_t newfd) {
    if (oldfd == newfd) {                           /* only checks that the descriptor is open */
        sys_file_t *sf = sys_file_get((int)oldfd);

        if (!sf) return -EBADF;
        sys_file_put(sf);
        return newfd;
    }
    return sys_dup2((int)oldfd, (int)newfd, false);
}

long sc_dup3(uint32_t oldfd, uint32_t newfd, uint32_t flags) {
    if (flags & ~(uint32_t)O_CLOEXEC || oldfd == newfd) return -EINVAL;
    return sys_dup2((int)oldfd, (int)newfd, (flags & O_CLOEXEC) != 0);
}

static long fcntl_lock(uint32_t fd, uint32_t cmd, uintptr_t arg) {
    struct flock64 fl;
    sys_file_t *sf;
    long r;

    if (copy_from_user(&fl, (const void *)arg, sizeof(fl)) != 0) return -EFAULT;
    sf = sys_file_get((int)fd);
    if (!sf) return -EBADF;
    r = locks_fcntl(sf->vfs_file, get_current_process()->files, cmd, &fl);
    sys_file_put(sf);
    if (r == 0 && (cmd == F_GETLK || cmd == F_OFD_GETLK) && copy_to_user((void *)arg, &fl, sizeof(fl)) != 0) r = -EFAULT;
    return r;
}

long sc_fcntl(uint32_t fd, uint32_t cmd, unsigned long arg) {
    sys_file_t *sf;
    long r;

    switch (cmd) {
    case F_DUPFD:         return sys_dupfd((int)fd, arg > INT32_MAX ? -1 : (int)arg, false);
    case F_DUPFD_CLOEXEC: return sys_dupfd((int)fd, arg > INT32_MAX ? -1 : (int)arg, true);
    case F_GETFD:
        if (!(sf = sys_file_get((int)fd))) return -EBADF;
        sys_file_put(sf);
        return sys_get_cloexec((int)fd) ? FD_CLOEXEC : 0;
    case F_SETFD:
        if (!(sf = sys_file_get((int)fd))) return -EBADF;
        sys_file_put(sf);
        sys_set_cloexec((int)fd, (arg & FD_CLOEXEC) != 0);
        return 0;
    case F_GETFL:
        if (!(sf = sys_file_get((int)fd))) return -EBADF;
        r = (sf->flags & ~(O_CREAT | O_EXCL | O_TRUNC | O_NOCTTY | O_CLOEXEC)) | O_LARGEFILE;
        sys_file_put(sf);
        return r;
    case F_SETFL:
        if (!(sf = sys_file_get((int)fd))) return -EBADF;
        if (sf->vfs_file->flags & O_PATH) { sys_file_put(sf); return -EBADF; }
        sf->flags = (sf->flags & ~(O_APPEND | O_NONBLOCK | O_NOATIME | O_ASYNC | O_DIRECT)) |
                    (int)(arg & (O_APPEND | O_NONBLOCK | O_NOATIME | O_ASYNC | O_DIRECT));
        sf->vfs_file->flags = (uint32_t)sf->flags;
        if (sf->vfs_file->vnode->fs_driver->set_nonblock)       /* drivers that block themselves (sockets) */
            sf->vfs_file->vnode->fs_driver->set_nonblock(sf->vfs_file->vnode, (arg & O_NONBLOCK) != 0);
        sys_file_put(sf);
        return 0;
    case F_GETLK: case F_SETLK: case F_SETLKW:
    case F_OFD_GETLK: case F_OFD_SETLK: case F_OFD_SETLKW:
        return fcntl_lock(fd, cmd, arg);
    default:
        return -EINVAL;
    }
}

long sc_pipe2(uintptr_t ufds, uint32_t flags) {
    int fds[2];

    if (flags & ~(uint32_t)(O_CLOEXEC | O_NONBLOCK)) return -EINVAL;
    int err = sys_pipe(fds, (int)(flags & O_NONBLOCK));
    if (err) return err;
    if (copy_to_user((void *)ufds, fds, sizeof(fds)) != 0) {
        sys_close(fds[0]);
        sys_close(fds[1]);
        return -EFAULT;
    }
    if (flags & O_CLOEXEC) { sys_set_cloexec(fds[0], true); sys_set_cloexec(fds[1], true); }
    return 0;
}

long sc_pipe(uintptr_t fds) { return sc_pipe2(fds, 0); }

/* The driver behind the descriptor reads and writes the user argument itself. */
long sc_ioctl(uint32_t fd, uint32_t cmd, uintptr_t arg) {
    sys_file_t *sf;

    if (cmd == FIOCLEX || cmd == FIONCLEX) {
        if (!(sf = sys_file_get((int)fd))) return -EBADF;
        sys_file_put(sf);
        sys_set_cloexec((int)fd, cmd == FIOCLEX);
        return 0;
    }
    if (cmd == FIONREAD) {                          /* bytes left in a regular file */
        struct kstat st;
        int32_t left = 0;

        if (!(sf = sys_file_get((int)fd))) return -EBADF;
        if (S_ISREG(sf->vfs_file->vnode->type) && !(sf->vfs_file->flags & O_PATH)) {
            long r = vfs_fstat(sf->vfs_file, &st);

            left = st.st_size > sf->vfs_file->offset ? (int32_t)(st.st_size - sf->vfs_file->offset) : 0;
            sys_file_put(sf);
            if (r) return r;
            return copy_to_user((void *)arg, &left, sizeof(left)) ? -EFAULT : 0;
        }
        sys_file_put(sf);
    }
    long rr = sys_ioctl((int)fd, cmd, (void *)arg);

    if (rr == -ENOTTY && cmd == FIONBIO) {                  /* pipes and files: the same as fcntl(F_SETFL, O_NONBLOCK) (Rust's std uses it) */
        int on = 0;

        if (copy_from_user(&on, (const void *)arg, sizeof(on))) return -EFAULT;
        if (!(sf = sys_file_get((int)fd))) return -EBADF;
        sf->flags = on ? (sf->flags | O_NONBLOCK) : (sf->flags & ~O_NONBLOCK);
        sf->vfs_file->flags = (uint32_t)sf->flags;
        if (sf->vfs_file->vnode->fs_driver->set_nonblock)
            sf->vfs_file->vnode->fs_driver->set_nonblock(sf->vfs_file->vnode, on != 0);
        sys_file_put(sf);
        return 0;
    }
    return rr;
}

//============================================================================
// read / write / seek
//============================================================================

static bool regular_file(uint32_t fd) {
    sys_file_t *sf = sys_file_get((int)fd);
    bool reg = sf && S_ISREG(sf->vfs_file->vnode->type);

    if (sf) sys_file_put(sf);
    return reg;
}

/* The bounce buffer for a transfer of count bytes; *chunk is its size. A transfer costs the file system some thousand
 * instructions per call besides the copy (locks, times, the inode's table entry), and a device a wake-up of its reader, so
 * a large one goes in pieces of IO_BIG. f: the file it reads or writes; reads: a regular file's buffer is no larger than
 * what is left of it, a device's than what waits there (a reader that polls asks for all it has room for and gets a line).
 * Files that are neither regular nor a device see pages, as before. */
static char *io_buf(const file_t *f, int64_t pos, size_t count, bool reads, size_t *chunk) {
    const vnode_t *v = f ? f->vnode : NULL;
    size_t want = count;
    char *buf;

    if (count > IO_CHUNK && v && (S_ISREG(v->type) || S_ISCHR(v->type))) {
        if (reads && S_ISREG(v->type) && v->inode && v->inode->size - pos < (int64_t)count)
            count = v->inode->size - pos > (int64_t)IO_CHUNK ? (size_t)(v->inode->size - pos) : IO_CHUNK;
        if (reads && S_ISCHR(v->type)) count = MIN(count, devfs_readable(v));
        *chunk = MIN(count, (size_t)IO_BIG);
        if (*chunk > IO_CHUNK && (buf = kmalloc_spare(*chunk)) != NULL) return buf;
    }
    *chunk = MIN(want, (size_t)IO_CHUNK);
    return kmalloc(*chunk);
}

static __attribute__((noinline)) char *transfer_buf(uint32_t fd, size_t count, bool is_write, size_t *chunk) {
    sys_file_t *sf = sys_file_get((int)fd);
    char *buf = io_buf(sf ? sf->vfs_file : NULL, sf ? sf->vfs_file->offset : 0, count, !is_write, chunk);

    if (sf) sys_file_put(sf);
    return buf;
}

/* One read or write of up to count bytes through a bounce buffer. */
static long transfer(uint32_t fd, uintptr_t ubuf, size_t count, bool is_write) {
    long total = 0;

    if (count > MAX_RW_COUNT) count = MAX_RW_COUNT;
    if (count == 0) {                               /* still reports a bad descriptor or a file that cannot be read */
        char dummy = 0;
        return is_write ? sys_write((int)fd, &dummy, 0) : sys_read((int)fd, &dummy, 0);
    }

    if (ubuf + count < ubuf || ubuf + count > USER_SPACE_MAX) return -EFAULT;      /* Linux: access_ok() on the whole buffer first */
    size_t chunk = count;
    char *kbuf = count <= IO_CHUNK ? kmalloc(count) : transfer_buf(fd, count, is_write, &chunk);
    if (!kbuf) return -ENOMEM;

    while ((size_t)total < count) {
        size_t n = count - total < chunk ? count - total : chunk;
        long r;

        if (is_write) {
            r = copy_from_user(kbuf, (const char *)ubuf + total, n) ? -EFAULT : sys_write((int)fd, kbuf, n);
        } else {
            r = sys_read((int)fd, kbuf, n);
            if (r > 0 && copy_to_user((char *)ubuf + total, kbuf, r) != 0) r = -EFAULT;
        }
        if (r < 0) { if (!total) total = r; break; }
        total += r;
        if ((size_t)r < n) break;                   /* short transfer: EOF, line, or full pipe */
        if (!is_write && (size_t)total < count && !regular_file(fd)) break;   /* pipes, ttys, sockets: no refill */
    }
    kfree(kbuf);
    return total;
}

long sc_read(uint32_t fd, uintptr_t buf, size_t count)  { return transfer(fd, buf, count, false); }
long sc_write(uint32_t fd, uintptr_t buf, size_t count) { return transfer(fd, buf, count, true); }

static long iov_transfer(uint32_t fd, uintptr_t iov, unsigned long cnt, bool is_write) {
    long total = 0;

    if (cnt > IOV_MAX) return -EINVAL;
    for (unsigned long i = 0; i < cnt; i++) {
        struct linux_iovec v;
        if (copy_from_user(&v, (const struct linux_iovec *)iov + i, sizeof(v)) != 0)
            return total ? total : -EFAULT;
        long r = transfer(fd, v.iov_base, v.iov_len, is_write);
        if (r < 0) return total ? total : r;
        total += r;
        if ((size_t)r < v.iov_len) break;
    }
    return total;
}

long sc_readv(uint32_t fd, uintptr_t iov, unsigned long cnt)  { return iov_transfer(fd, iov, cnt, false); }
long sc_writev(uint32_t fd, uintptr_t iov, unsigned long cnt) { return iov_transfer(fd, iov, cnt, true); }

/* pread64/pwrite64: the transfer runs at `pos` and leaves the file offset alone. */
static long positional(uint32_t fd, uintptr_t ubuf, size_t count, int64_t pos, bool is_write) {
    sys_file_t *sf = sys_file_get((int)fd);
    long total = 0;
    char *kbuf = NULL;

    if (!sf) return -EBADF;
    file_t *f = sf->vfs_file;
    if (pos < 0) { sys_file_put(sf); return -EINVAL; }
    if (!vfs_file_is_seekable(f) && !(f->flags & O_PATH)) { sys_file_put(sf); return -ESPIPE; }
    if (count > MAX_RW_COUNT) count = MAX_RW_COUNT;
    if (count && (ubuf + count < ubuf || ubuf + count > USER_SPACE_MAX)) { sys_file_put(sf); return -EFAULT; }
    if (count) {
        size_t chunk;
        kbuf = io_buf(f, pos, count, !is_write, &chunk);
        if (!kbuf) { sys_file_put(sf); return -ENOMEM; }
        while ((size_t)total < count) {
            size_t n = count - total < chunk ? count - total : chunk;
            long r;

            if (is_write) r = copy_from_user(kbuf, (const char *)ubuf + total, n) ? -EFAULT : vfs_pwrite(f, kbuf, n, pos + total);
            else {
                r = vfs_pread(f, kbuf, n, pos + total);
                if (r > 0 && copy_to_user((char *)ubuf + total, kbuf, r) != 0) r = -EFAULT;
            }
            if (r < 0) { if (!total) total = r; break; }
            total += r;
            if ((size_t)r < n) break;
        }
        kfree(kbuf);
    } else {
        char dummy = 0;
        total = is_write ? vfs_pwrite(f, &dummy, 0, pos) : vfs_pread(f, &dummy, 0, pos);
    }
    sys_file_put(sf);
    return total;
}

long sc_pread64(uint32_t fd, uintptr_t buf, size_t count, int64_t pos)  { return positional(fd, buf, count, pos, false); }
long sc_pwrite64(uint32_t fd, uintptr_t buf, size_t count, int64_t pos) { return positional(fd, buf, count, pos, true); }

static long pvec(uint32_t fd, uintptr_t iov, unsigned long cnt, int64_t pos, bool is_write) {
    long total = 0;

    if (cnt > IOV_MAX || pos < -1) return -EINVAL;
    for (unsigned long i = 0; i < cnt; i++) {
        struct linux_iovec v;
        long r;

        if (copy_from_user(&v, (const struct linux_iovec *)iov + i, sizeof(v)) != 0) return total ? total : -EFAULT;
        r = pos == -1 ? transfer(fd, v.iov_base, v.iov_len, is_write)
                      : positional(fd, v.iov_base, v.iov_len, pos + total, is_write);
        if (r < 0) return total ? total : r;
        total += r;
        if ((size_t)r < v.iov_len) break;
    }
    return total;
}

long sc_preadv(uint32_t fd, uintptr_t iov, unsigned long cnt, int64_t pos) {
    return pos < 0 ? -EINVAL : pvec(fd, iov, cnt, pos, false);
}
long sc_pwritev(uint32_t fd, uintptr_t iov, unsigned long cnt, int64_t pos) {
    return pos < 0 ? -EINVAL : pvec(fd, iov, cnt, pos, true);
}
long sc_preadv2(uint32_t fd, uintptr_t iov, unsigned long cnt, int64_t pos, uint32_t flags) {
    return flags & ~0x1fu ? -EOPNOTSUPP : pvec(fd, iov, cnt, pos, false);
}
long sc_pwritev2(uint32_t fd, uintptr_t iov, unsigned long cnt, int64_t pos, uint32_t flags) {
    return flags & ~0x1fu ? -EOPNOTSUPP : pvec(fd, iov, cnt, pos, true);
}

long sc_lseek(uint32_t fd, int64_t off, uint32_t whence) { WITH_FD((int)fd, vfs_lseek(f, off, (int)whence)); }

/* sendfile: bytes from a seekable file to any descriptor. */
long sc_sendfile(uint32_t out_fd, uint32_t in_fd, uintptr_t uoff, size_t count) {
    sys_file_t *in = sys_file_get((int)in_fd), *out = sys_file_get((int)out_fd);
    int64_t off = 0;
    long total = 0, r = 0;
    size_t chunk;
    char *kbuf;

    if (!in || !out) { r = -EBADF; goto done; }
    if (!S_ISREG(in->vfs_file->vnode->type) && !S_ISBLK(in->vfs_file->vnode->type)) { r = -EINVAL; goto done; }
    if (uoff) {
        if (copy_from_user(&off, (const void *)uoff, sizeof(off)) != 0) { r = -EFAULT; goto done; }
        if (off < 0) { r = -EINVAL; goto done; }
    }
    if (count > MAX_RW_COUNT) count = MAX_RW_COUNT;
    kbuf = io_buf(S_ISREG(out->vfs_file->vnode->type) ? in->vfs_file : NULL, uoff ? off : in->vfs_file->offset, count ? count : 1, true, &chunk);
    if (!kbuf) { r = -ENOMEM; goto done; }
    while ((size_t)total < count) {
        size_t n = count - total < chunk ? count - total : chunk;
        long got = uoff ? vfs_pread(in->vfs_file, kbuf, n, off + total) : vfs_read(in->vfs_file, kbuf, n);
        long put;

        if (got < 0) { r = got; break; }
        if (got == 0) break;
        put = vfs_write(out->vfs_file, kbuf, got);
        if (put < 0) { r = put; break; }
        if (!uoff && put < got) vfs_lseek(in->vfs_file, put - got, SEEK_CUR);     /* take back what was not written */
        total += put;
        if (put < got) break;
    }
    kfree(kbuf);
    if (uoff && total && copy_to_user((void *)uoff, &(int64_t){ off + total }, sizeof(off)) != 0) r = -EFAULT, total = 0;
    if (total) r = total;
done:
    if (in) sys_file_put(in);
    if (out) sys_file_put(out);
    return r;
}

long sc_copy_file_range(uint32_t fd_in, uintptr_t uoff_in, uint32_t fd_out, uintptr_t uoff_out, size_t len, uint32_t flags) {
    sys_file_t *in = NULL, *out = NULL;
    int64_t oin = 0, oout = 0;
    long total = 0, r = 0;
    size_t chunk;
    char *kbuf = NULL;

    if (flags) return -EINVAL;
    in = sys_file_get((int)fd_in);
    out = sys_file_get((int)fd_out);
    if (!in || !out) { r = -EBADF; goto done; }
    if ((in->vfs_file->flags & O_PATH) || (out->vfs_file->flags & O_PATH) ||
        (in->vfs_file->flags & O_ACCMODE) == O_WRONLY || (out->vfs_file->flags & O_ACCMODE) == O_RDONLY ||
        (out->vfs_file->flags & O_APPEND)) { r = -EBADF; goto done; }
    if (S_ISDIR(in->vfs_file->vnode->type) || S_ISDIR(out->vfs_file->vnode->type)) { r = -EISDIR; goto done; }
    if (!S_ISREG(in->vfs_file->vnode->type) || !S_ISREG(out->vfs_file->vnode->type)) { r = -EINVAL; goto done; }
    if (uoff_in && copy_from_user(&oin, (const void *)uoff_in, sizeof(oin)) != 0) { r = -EFAULT; goto done; }
    if (uoff_out && copy_from_user(&oout, (const void *)uoff_out, sizeof(oout)) != 0) { r = -EFAULT; goto done; }
    if (!uoff_in) oin = in->vfs_file->offset;
    if (!uoff_out) oout = out->vfs_file->offset;
    if (oin < 0 || oout < 0) { r = -EINVAL; goto done; }
    if (len > MAX_RW_COUNT) len = MAX_RW_COUNT;
    if (in->vfs_file->vnode->inode && in->vfs_file->vnode->inode == out->vfs_file->vnode->inode &&
        oin < oout + (int64_t)len && oout < oin + (int64_t)len) { r = -EINVAL; goto done; }
    kbuf = io_buf(in->vfs_file, oin, len ? len : 1, true, &chunk);
    if (!kbuf) { r = -ENOMEM; goto done; }
    while ((size_t)total < len) {
        size_t n = len - total < chunk ? len - total : chunk;
        long got = vfs_pread(in->vfs_file, kbuf, n, oin + total), put;

        if (got < 0) { r = got; break; }
        if (got == 0) break;
        put = vfs_pwrite(out->vfs_file, kbuf, got, oout + total);
        if (put < 0) { r = put; break; }
        total += put;
        if (put < got) break;
    }
    kfree(kbuf);
    if (total) {
        if (uoff_in) { int64_t v = oin + total; if (copy_to_user((void *)uoff_in, &v, sizeof(v)) != 0) r = -EFAULT; }
        else in->vfs_file->offset = oin + total;
        if (uoff_out) { int64_t v = oout + total; if (copy_to_user((void *)uoff_out, &v, sizeof(v)) != 0) r = -EFAULT; }
        else out->vfs_file->offset = oout + total;
        if (r >= 0) r = total;
    }
done:
    if (in) sys_file_put(in);
    if (out) sys_file_put(out);
    return r;
}

long sc_fallocate(uint32_t fd, int mode, int64_t off, int64_t len) { WITH_FD((int)fd, vfs_fallocate(f, mode, off, len)); }

//============================================================================
// Extended attributes
//============================================================================

/* The inode a path (or, with path == 0, a descriptor) names, held until xattr_done(). follow: through a final symbolic link. */
struct xtarget { struct nameidata nd; sys_file_t *sf; struct inode *inode; };

static long xattr_target(struct xtarget *t, int fd, uintptr_t upath, bool follow) {
    char *name;
    long rc;

    t->sf = NULL;
    t->inode = NULL;
    if (!upath) {
        t->sf = sys_file_get(fd);
        if (!t->sf) return -EBADF;
        if (t->sf->vfs_file->path.dentry) t->inode = t->sf->vfs_file->path.dentry->inode;
        if (!t->inode) { sys_file_put(t->sf); t->sf = NULL; return -EOPNOTSUPP; }
        return 0;
    }
    if ((rc = getname(upath, false, &name)) != 0) return rc;
    rc = vfs_walk(NULL, name, follow ? LOOKUP_FOLLOW : 0, &t->nd);
    kfree(name);
    if (rc) return rc;
    t->inode = t->nd.path.dentry->inode;
    return 0;
}

static void xattr_done(struct xtarget *t) {
    if (t->sf) sys_file_put(t->sf);
    else if (t->inode) path_put(&t->nd.path);
}

static long xattr_name(uintptr_t uname, char *name) {
    long rc = copy_path_from_user((const char *)uname, name, 256);

    return rc == -ENAMETOOLONG ? -ERANGE : rc;
}

static long do_setxattr(struct xtarget *t, uintptr_t uname, uintptr_t uval, size_t len, int flags) {
    char name[256];
    void *val = NULL;
    long rc;

    if (len > 65536) { xattr_done(t); return -E2BIG; }
    if ((rc = xattr_name(uname, name)) == 0 && len && !(val = kmalloc(len))) rc = -ENOMEM;
    if (rc == 0 && len && copy_from_user(val, (const void *)uval, len) != 0) rc = -EFAULT;
    if (rc == 0) rc = vfs_setxattr(t->inode, name, val ? val : "", len, flags);
    kfree(val);
    xattr_done(t);
    return rc;
}

static long do_getxattr(struct xtarget *t, uintptr_t uname, uintptr_t uval, size_t size) {
    char name[256];
    void *buf = NULL;
    long rc;

    if (size > 65536) size = 65536;
    if ((rc = xattr_name(uname, name)) == 0 && size && !(buf = kmalloc(size))) rc = -ENOMEM;
    if (rc == 0) rc = vfs_getxattr(t->inode, name, buf, size);
    if (rc > 0 && size && copy_to_user((void *)uval, buf, (size_t)rc) != 0) rc = -EFAULT;
    kfree(buf);
    xattr_done(t);
    return rc;
}

static long do_listxattr(struct xtarget *t, uintptr_t ulist, size_t size) {
    char *buf = NULL;
    long rc;

    if (size > 65536) size = 65536;
    if (size && !(buf = kmalloc(size))) { xattr_done(t); return -ENOMEM; }
    rc = vfs_listxattr(t->inode, buf, size);
    if (rc > 0 && size && copy_to_user((void *)ulist, buf, (size_t)rc) != 0) rc = -EFAULT;
    kfree(buf);
    xattr_done(t);
    return rc;
}

static long do_removexattr(struct xtarget *t, uintptr_t uname) {
    char name[256];
    long rc = xattr_name(uname, name);

    if (rc == 0) rc = vfs_removexattr(t->inode, name);
    xattr_done(t);
    return rc;
}

long sc_setxattr(uintptr_t p, uintptr_t n, uintptr_t v, size_t l, int f) { struct xtarget t; long rc = xattr_target(&t, -1, p, true); return rc ? rc : do_setxattr(&t, n, v, l, f); }
long sc_lsetxattr(uintptr_t p, uintptr_t n, uintptr_t v, size_t l, int f) { struct xtarget t; long rc = xattr_target(&t, -1, p, false); return rc ? rc : do_setxattr(&t, n, v, l, f); }
long sc_fsetxattr(uint32_t fd, uintptr_t n, uintptr_t v, size_t l, int f) { struct xtarget t; long rc = xattr_target(&t, (int)fd, 0, false); return rc ? rc : do_setxattr(&t, n, v, l, f); }
long sc_getxattr(uintptr_t p, uintptr_t n, uintptr_t v, size_t l) { struct xtarget t; long rc = xattr_target(&t, -1, p, true); return rc ? rc : do_getxattr(&t, n, v, l); }
long sc_lgetxattr(uintptr_t p, uintptr_t n, uintptr_t v, size_t l) { struct xtarget t; long rc = xattr_target(&t, -1, p, false); return rc ? rc : do_getxattr(&t, n, v, l); }
long sc_fgetxattr(uint32_t fd, uintptr_t n, uintptr_t v, size_t l) { struct xtarget t; long rc = xattr_target(&t, (int)fd, 0, false); return rc ? rc : do_getxattr(&t, n, v, l); }
long sc_listxattr(uintptr_t p, uintptr_t b, size_t l) { struct xtarget t; long rc = xattr_target(&t, -1, p, true); return rc ? rc : do_listxattr(&t, b, l); }
long sc_llistxattr(uintptr_t p, uintptr_t b, size_t l) { struct xtarget t; long rc = xattr_target(&t, -1, p, false); return rc ? rc : do_listxattr(&t, b, l); }
long sc_flistxattr(uint32_t fd, uintptr_t b, size_t l) { struct xtarget t; long rc = xattr_target(&t, (int)fd, 0, false); return rc ? rc : do_listxattr(&t, b, l); }
long sc_removexattr(uintptr_t p, uintptr_t n) { struct xtarget t; long rc = xattr_target(&t, -1, p, true); return rc ? rc : do_removexattr(&t, n); }
long sc_lremovexattr(uintptr_t p, uintptr_t n) { struct xtarget t; long rc = xattr_target(&t, -1, p, false); return rc ? rc : do_removexattr(&t, n); }
long sc_fremovexattr(uint32_t fd, uintptr_t n) { struct xtarget t; long rc = xattr_target(&t, (int)fd, 0, false); return rc ? rc : do_removexattr(&t, n); }


long sc_flock(uint32_t fd, uint32_t op) { WITH_FD((int)fd, locks_flock(f, (int)op)); }

//============================================================================
// Names: create, remove, link
//============================================================================

long sc_unlinkat(int dirfd, uintptr_t path, uint32_t flags) {
    struct base b;
    char *name;
    int rc;

    if (flags & ~(uint32_t)AT_REMOVEDIR) return -EINVAL;
    rc = getname(path, false, &name);
    if (rc) return rc;
    rc = base_get(dirfd, name, &b);
    if (!rc) { rc = vfs_unlink_at(b.start, name, (flags & AT_REMOVEDIR) != 0); base_put(&b); }
    kfree(name);
    return rc;
}

long sc_unlink(uintptr_t path) { return sc_unlinkat(AT_FDCWD, path, 0); }
long sc_rmdir(uintptr_t path)  { return sc_unlinkat(AT_FDCWD, path, AT_REMOVEDIR); }

long sc_mkdirat(int dirfd, uintptr_t path, uint32_t mode) {
    struct base b;
    char *name;
    int rc = getname(path, false, &name);

    if (rc) return rc;
    rc = base_get(dirfd, name, &b);
    if (!rc) { rc = vfs_mkdir_at(b.start, name, mode & 07777); base_put(&b); }
    kfree(name);
    return rc;
}

long sc_mkdir(uintptr_t path, uint32_t mode) { return sc_mkdirat(AT_FDCWD, path, mode); }

long sc_mknodat(int dirfd, uintptr_t path, uint32_t mode, uint64_t dev) {
    struct base b;
    char *name;
    int rc = getname(path, false, &name);

    if (rc) return rc;
    if (!(mode & S_IFMT)) mode |= S_IFREG;
    rc = base_get(dirfd, name, &b);
    if (!rc) { rc = vfs_mknod_at(b.start, name, mode, (uint32_t)dev); base_put(&b); }
    kfree(name);
    return rc;
}

long sc_mknod(uintptr_t path, uint32_t mode, uint64_t dev) { return sc_mknodat(AT_FDCWD, path, mode, dev); }

long sc_symlinkat(uintptr_t target, int newdirfd, uintptr_t linkpath) {
    struct base b;
    char *tgt, *name;
    int rc = getname(target, false, &tgt);

    if (rc) return rc;
    rc = getname(linkpath, false, &name);
    if (!rc) {
        rc = base_get(newdirfd, name, &b);
        if (!rc) { rc = vfs_symlink_at(tgt, b.start, name); base_put(&b); }
        kfree(name);
    }
    kfree(tgt);
    return rc;
}

long sc_symlink(uintptr_t target, uintptr_t linkpath) { return sc_symlinkat(target, AT_FDCWD, linkpath); }

long sc_readlinkat(int dirfd, uintptr_t path, uintptr_t ubuf, long size) {
    struct base b;
    char *name, *kbuf;
    int rc;

    if (size <= 0) return -EINVAL;
    rc = getname(path, true, &name);
    if (rc) return rc;
    if (size > PATH_MAX_SYS) size = PATH_MAX_SYS;
    kbuf = kmalloc(size);
    if (!kbuf) { kfree(name); return -ENOMEM; }
    if (!name[0]) {                                 /* an empty name is the descriptor itself (an O_PATH link) */
        sys_file_t *sf = dirfd == AT_FDCWD ? NULL : sys_file_get(dirfd);

        rc = dirfd == AT_FDCWD ? -ENOENT : sf ? (sf->vfs_file->path.dentry ? 0 : -EINVAL) : -EBADF;
        if (!rc) rc = vfs_readlink_at(&sf->vfs_file->path, "", kbuf, size);
        if (sf) sys_file_put(sf);
    } else if ((rc = (int)procfs_readlink(name, kbuf, size)) != -ENOENT) {
        /* /proc/<pid>/exe: procfs has no symlinks of its own, the name is answered here */
    } else {
        rc = base_get(dirfd, name, &b);
        if (!rc) { rc = vfs_readlink_at(b.start, name, kbuf, size); base_put(&b); }
    }
    if (rc > 0 && copy_to_user((void *)ubuf, kbuf, rc) != 0) rc = -EFAULT;
    kfree(kbuf);
    kfree(name);
    return rc;
}

long sc_readlink(uintptr_t path, uintptr_t buf, long size) { return sc_readlinkat(AT_FDCWD, path, buf, size); }

long sc_linkat(int olddirfd, uintptr_t oldpath, int newdirfd, uintptr_t newpath, uint32_t flags) {
    struct base ob, nb;
    char *on, *nn;
    int rc;

    if (flags & ~(uint32_t)(AT_SYMLINK_FOLLOW | AT_EMPTY_PATH)) return -EINVAL;
    rc = getname(oldpath, (flags & AT_EMPTY_PATH) != 0, &on);
    if (rc) return rc;
    rc = getname(newpath, false, &nn);
    if (rc) { kfree(on); return rc; }
    if (!on[0]) {                                   /* AT_EMPTY_PATH: the file behind the descriptor (Linux asks for a capability) */
        sys_file_t *sf = olddirfd == AT_FDCWD ? NULL : sys_file_get(olddirfd);

        rc = !capable(CAP_DAC_READ_SEARCH) ? -ENOENT : olddirfd == AT_FDCWD ? -ENOENT : !sf ? -EBADF : sf->vfs_file->path.dentry ? 0 : -ENOENT;
        if (!rc) rc = base_get(newdirfd, nn, &nb);
        if (!rc) {
            rc = vfs_link_at(&sf->vfs_file->path, "", nb.start, nn, false);
            base_put(&nb);
        }
        if (sf) sys_file_put(sf);
        kfree(on);
        kfree(nn);
        return rc;
    }
    rc = base_get(olddirfd, on, &ob);
    if (!rc) {
        rc = base_get(newdirfd, nn, &nb);
        if (!rc) {
            rc = vfs_link_at(ob.start, on, nb.start, nn, (flags & AT_SYMLINK_FOLLOW) != 0);
            base_put(&nb);
        }
        base_put(&ob);
    }
    kfree(on);
    kfree(nn);
    return rc;
}

long sc_link(uintptr_t from, uintptr_t to) { return sc_linkat(AT_FDCWD, from, AT_FDCWD, to, 0); }

long sc_renameat2(int olddirfd, uintptr_t oldpath, int newdirfd, uintptr_t newpath, uint32_t flags) {
    struct base ob, nb;
    char *on, *nn;
    int rc;

    if (flags & ~(uint32_t)(RENAME_NOREPLACE | RENAME_EXCHANGE | RENAME_WHITEOUT)) return -EINVAL;
    if ((flags & RENAME_NOREPLACE) && (flags & RENAME_EXCHANGE)) return -EINVAL;
    if (flags & RENAME_WHITEOUT) return -EINVAL;
    rc = getname(oldpath, false, &on);
    if (rc) return rc;
    rc = getname(newpath, false, &nn);
    if (rc) { kfree(on); return rc; }
    rc = base_get(olddirfd, on, &ob);
    if (!rc) {
        rc = base_get(newdirfd, nn, &nb);
        if (!rc) {
            rc = vfs_rename_at(ob.start, on, nb.start, nn, flags);
            base_put(&nb);
        }
        base_put(&ob);
    }
    kfree(on);
    kfree(nn);
    return rc;
}

long sc_renameat(int od, uintptr_t op, int nd, uintptr_t np) { return sc_renameat2(od, op, nd, np, 0); }
long sc_rename(uintptr_t from, uintptr_t to) { return sc_renameat2(AT_FDCWD, from, AT_FDCWD, to, 0); }

//============================================================================
// Attributes: mode, owner, times, size
//============================================================================

/* Applies ia to the file behind fd (O_PATH descriptors only when `path_ok`) or, for AT_FDCWD, the working directory. */
static long fd_setattr(int fd, const struct iattr *ia, bool path_ok) {
    sys_file_t *sf;
    long r;

    if (fd == AT_FDCWD && path_ok) return vfs_notify_change(get_current_process()->fs->cwd.dentry, ia);
    sf = sys_file_get(fd);
    if (!sf) return -EBADF;
    if (path_ok && (sf->vfs_file->flags & O_PATH) && sf->vfs_file->path.dentry) r = vfs_notify_change(sf->vfs_file->path.dentry, ia);
    else r = vfs_fsetattr(sf->vfs_file, ia);
    sys_file_put(sf);
    return r;
}

static long setattr_common(int dirfd, uintptr_t upath, unsigned atflags, const struct iattr *ia) {
    struct base b;
    char *name;
    int rc = getname(upath, (atflags & AT_EMPTY_PATH) != 0, &name);

    if (rc) return rc;
    if (!name[0]) { kfree(name); return fd_setattr(dirfd, ia, true); }
    rc = base_get(dirfd, name, &b);
    if (!rc) { rc = vfs_setattr_at(b.start, name, follow(atflags), ia); base_put(&b); }
    kfree(name);
    return rc;
}

static struct iattr mode_attr(uint32_t mode) {
    struct iattr ia = { .valid = ATTR_MODE, .mode = mode & 07777 };

    return ia;
}

long sc_fchmodat2(int dirfd, uintptr_t path, uint32_t mode, uint32_t flags) {
    struct iattr ia = mode_attr(mode);

    if (flags & ~(uint32_t)(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
    return setattr_common(dirfd, path, flags, &ia);
}
long sc_fchmodat(int dirfd, uintptr_t path, uint32_t mode) { return sc_fchmodat2(dirfd, path, mode, 0); }
long sc_chmod(uintptr_t path, uint32_t mode) { return sc_fchmodat2(AT_FDCWD, path, mode, 0); }
long sc_fchmod(uint32_t fd, uint32_t mode) {
    struct iattr ia = mode_attr(mode);

    return fd_setattr((int)fd, &ia, false);
}

static struct iattr owner_attr(uint32_t uid, uint32_t gid) {
    struct iattr ia = { 0 };

    if (uid != (uint32_t)-1) { ia.valid |= ATTR_UID; ia.uid = uid; }
    if (gid != (uint32_t)-1) { ia.valid |= ATTR_GID; ia.gid = gid; }
    return ia;
}

long sc_fchownat(int dirfd, uintptr_t path, uint32_t uid, uint32_t gid, uint32_t flags) {
    struct iattr ia = owner_attr(uid, gid);

    if (flags & ~(uint32_t)(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
    return setattr_common(dirfd, path, flags, &ia);
}
long sc_chown(uintptr_t path, uint32_t uid, uint32_t gid) { return sc_fchownat(AT_FDCWD, path, uid, gid, 0); }
long sc_lchown(uintptr_t path, uint32_t uid, uint32_t gid) { return sc_fchownat(AT_FDCWD, path, uid, gid, AT_SYMLINK_NOFOLLOW); }
long sc_fchown(uint32_t fd, uint32_t uid, uint32_t gid) {
    struct iattr ia = owner_attr(uid, gid);

    return fd_setattr((int)fd, &ia, false);
}

static bool valid_nsec(int64_t ns) { return ns >= 0 && ns < 1000000000; }

/* times: two {sec, nsec} pairs, nsec may be UTIME_NOW or UTIME_OMIT; NULL means both now. */
static long times_attr(const int64_t *t, struct iattr *ia) {
    bool now_only = true, any_now = false;

    memset(ia, 0, sizeof(*ia));
    if (!t) {
        ia->valid = ATTR_ATIME | ATTR_MTIME | ATTR_TOUCH;
        ktime_now(&ia->atime);
        ia->mtime = ia->atime;
        return 0;
    }
    for (int k = 0; k < 2; k++) {
        struct ktime *dst = k ? &ia->mtime : &ia->atime;
        unsigned bit = k ? ATTR_MTIME : ATTR_ATIME;
        int64_t ns = t[2 * k + 1];

        if (ns == UTIME_OMIT) continue;
        if (ns == UTIME_NOW) { ktime_now(dst); any_now = true; }
        else {
            if (!valid_nsec(ns)) return -EINVAL;
            dst->sec = t[2 * k];
            dst->nsec = ns;
            now_only = false;
        }
        ia->valid |= bit;
    }
    if (ia->valid && now_only && any_now) ia->valid |= ATTR_TOUCH;
    return 0;
}

long sc_utimensat(int dirfd, uintptr_t path, uintptr_t utimes, uint32_t flags) {
    int64_t t[4];
    struct iattr ia;
    long rc;

    if (flags & ~(uint32_t)(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
    if (utimes && copy_from_user(t, (const void *)utimes, sizeof(t)) != 0) return -EFAULT;
    rc = times_attr(utimes ? t : NULL, &ia);
    if (rc) return rc;
    if (!path) {                                    /* futimens */
        if (!(ia.valid & (ATTR_ATIME | ATTR_MTIME))) { sys_file_t *sf = sys_file_get(dirfd); if (!sf) return -EBADF; sys_file_put(sf); return 0; }
        return fd_setattr(dirfd, &ia, false);
    }
    return setattr_common(dirfd, path, flags, &ia);
}

/* utimes(2) and futimesat(2) use struct timeval. */
static long timeval_times(int dirfd, uintptr_t path, uintptr_t utv) {
    int64_t tv[4], t[4];
    struct iattr ia;
    long rc;

    if (utv) {
        if (copy_from_user(tv, (const void *)utv, sizeof(tv)) != 0) return -EFAULT;
        for (int k = 0; k < 2; k++) {
            if (tv[2 * k + 1] < 0 || tv[2 * k + 1] >= 1000000) return -EINVAL;
            t[2 * k] = tv[2 * k];
            t[2 * k + 1] = tv[2 * k + 1] * 1000;
        }
    }
    rc = times_attr(utv ? t : NULL, &ia);
    return rc ? rc : setattr_common(dirfd, path, 0, &ia);
}

long sc_utimes(uintptr_t path, uintptr_t tv) { return timeval_times(AT_FDCWD, path, tv); }
long sc_futimesat(int dirfd, uintptr_t path, uintptr_t tv) { return timeval_times(dirfd, path, tv); }

long sc_utime(uintptr_t path, uintptr_t utimes) {
    int64_t ut[2], t[4];
    struct iattr ia;
    long rc;

    if (utimes) {
        if (copy_from_user(ut, (const void *)utimes, sizeof(ut)) != 0) return -EFAULT;
        t[0] = ut[0]; t[1] = 0; t[2] = ut[1]; t[3] = 0;
    }
    rc = times_attr(utimes ? t : NULL, &ia);
    return rc ? rc : setattr_common(AT_FDCWD, path, 0, &ia);
}

long sc_truncate(uintptr_t path, int64_t len) {
    struct nameidata nd;
    file_t *f;
    char *name;
    int rc;

    if (len < 0) return -EINVAL;
    rc = getname(path, false, &name);
    if (rc) return rc;
    rc = vfs_walk(NULL, name, LOOKUP_FOLLOW, &nd);
    if (!rc) {
        uint32_t mode = nd.path.dentry->inode->mode;

        rc = S_ISDIR(mode) ? -EISDIR : !S_ISREG(mode) ? -EINVAL : 0;
        path_put(&nd.path);
    }
    if (!rc) rc = vfs_open_at(NULL, name, O_WRONLY, 0, &f);
    kfree(name);
    if (rc) return rc;
    rc = vfs_ftruncate(f, len);
    vfs_close(f);
    return rc;
}

long sc_ftruncate(uint32_t fd, int64_t len) {
    if (len < 0) return -EINVAL;                    /* checked before the descriptor, as Linux does */
    WITH_FD((int)fd, vfs_ftruncate(f, len));
}

long sc_umask(uint32_t mask) {
    pcb_t *p = get_current_process();
    uint32_t old = p->fs->umask;

    p->fs->umask = mask & 0777;
    return old;
}

long sc_sync(void) {
    vfs_sync();
    return 0;
}

long sc_syncfs(uint32_t fd) {
    sys_file_t *sf = sys_file_get((int)fd);

    if (!sf) return -EBADF;
    sys_file_put(sf);
    vfs_sync();
    return 0;
}

long sc_fsync(uint32_t fd) { WITH_FD((int)fd, vfs_fsync(f)); }

//============================================================================
// Mounts, working directory, access
//============================================================================

/* mount(source, target, fstype, flags, data): "fat" mounts an ATA disk given as "hdb" or "/dev/hdb";
 * the root disk is already mounted (-EBUSY). devfs, procfs and tmpfs take no device; data is the option string. */
long sc_mount(uintptr_t source, uintptr_t target, uintptr_t fstype, uintptr_t flags, uintptr_t data) {
    char dev[16], fs[16], opts[256] = "";
    const char *name = NULL;
    struct nameidata nd;
    char *tname = NULL, *abs;
    int err;

    (void)flags;
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    err = fstype ? 0 : -EINVAL;
    if (!err) err = copy_path_from_user((const char *)fstype, fs, sizeof(fs));
    if (!err && data) {
        err = copy_path_from_user((const char *)data, opts, sizeof(opts));
        if (err == -ENOENT) err = 0;
    }
    if (!err) err = getname(target, false, &tname);
    if (err) { kfree(tname); return err; }
    abs = kmalloc(PATH_MAX_SYS);
    if (!abs) { kfree(tname); return -ENOMEM; }
    err = vfs_walk(NULL, tname, LOOKUP_FOLLOW | LOOKUP_DIRECTORY, &nd);
    if (!err) {
        err = d_path(&nd.path, abs, PATH_MAX_SYS);
        path_put(&nd.path);
        if (err > 0) err = 0;
    }
    if (!err && strcmp(fs, "fat") == 0) {
        err = copy_path_from_user((const char *)source, dev, sizeof(dev));
        name = strncmp(dev, "/dev/", 5) == 0 ? dev + 5 : dev;
        if (!err) err = fs_attach_disk(name);
    }
    if (!err) err = vfs_mount(abs, fs, name, opts);
    kfree(abs);
    kfree(tname);
    return err;
}

long sc_umount2(uintptr_t target, uint32_t flags) {
    struct nameidata nd;
    char *tname, *abs;
    int err;

    (void)flags;
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    err = getname(target, false, &tname);
    if (err) return err;
    abs = kmalloc(PATH_MAX_SYS);
    if (!abs) { kfree(tname); return -ENOMEM; }
    err = vfs_walk(NULL, tname, LOOKUP_FOLLOW, &nd);
    if (!err) {
        if (nd.path.dentry != nd.path.mnt->root) err = -EINVAL;                 /* not the root of a mount */
        else err = d_path(&nd.path, abs, PATH_MAX_SYS);
        path_put(&nd.path);
        if (err > 0) err = vfs_umount(abs);
    }
    kfree(abs);
    kfree(tname);
    return err;
}

long sc_chdir(uintptr_t path) {
    struct nameidata nd;
    char *name;
    int rc = getname(path, false, &name);

    if (rc) return rc;
    rc = vfs_walk(NULL, name, LOOKUP_FOLLOW | LOOKUP_DIRECTORY, &nd);
    kfree(name);
    if (rc) return rc;
    rc = vfs_chdir_path(&nd.path);
    path_put(&nd.path);
    return rc;
}

long sc_fchdir(uint32_t fd) {
    sys_file_t *sf = sys_file_get((int)fd);
    long r;

    if (!sf) return -EBADF;
    r = sf->vfs_file->path.dentry ? vfs_chdir_path(&sf->vfs_file->path) : -ENOTDIR;
    sys_file_put(sf);
    return r;
}

long sc_getcwd(uintptr_t buf, size_t size) {
    char *k = kmalloc(PATH_MAX_SYS);
    int len;

    if (!k) return -ENOMEM;
    len = d_path(&get_current_process()->fs->cwd, k, PATH_MAX_SYS);
    if (len > 0 && (size_t)len > size) len = -ERANGE;
    if (len > 0 && copy_to_user((void *)buf, k, len) != 0) len = -EFAULT;
    kfree(k);
    return len;                                     /* Linux returns the length with the NUL */
}

long sc_faccessat2(int dirfd, uintptr_t path, uint32_t mode, uint32_t flags) {
    struct base b;
    char *name;
    int rc;

    if (mode & ~(uint32_t)7 || flags & ~(uint32_t)(AT_EACCESS | AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
    rc = getname(path, (flags & AT_EMPTY_PATH) != 0, &name);
    if (rc) return rc;
    if (!name[0]) {                                 /* the descriptor itself */
        struct kstat st;

        kfree(name);
        if (dirfd == AT_FDCWD) return 0;
        WITH_FD(dirfd, vfs_fstat(f, &st));
    }
    int nfd;

    if ((flags & AT_SYMLINK_NOFOLLOW) == 0 && procfs_fd_name(name, &nfd)) {
        sys_file_t *sf = sys_file_get(nfd);

        kfree(name);
        if (!sf) return -ENOENT;
        sys_file_put(sf);
        return 0;
    }
    if (follow(flags)) procfs_follow_exe(name, PATH_MAX_SYS);
    rc = base_get(dirfd, name, &b);
    if (!rc) {
        rc = vfs_access_at(b.start, name, (int)mode, follow(flags), (flags & AT_EACCESS) != 0);
        base_put(&b);
    }
    kfree(name);
    return rc;
}

long sc_faccessat(int dirfd, uintptr_t path, uint32_t mode) { return sc_faccessat2(dirfd, path, mode, 0); }
long sc_access(uintptr_t path, uint32_t mode) { return sc_faccessat2(AT_FDCWD, path, mode, 0); }

//============================================================================
// stat, directories
//============================================================================

/* stat of dirfd + path with the AT_ flags of newfstatat and statx. */
static long stat_common(int dirfd, uintptr_t path, uint32_t flags, struct kstat *st) {
    struct base b;
    char *name;
    int rc = getname(path, (flags & AT_EMPTY_PATH) != 0, &name);

    if (rc) return rc;
    if (!name[0]) {
        kfree(name);
        if (dirfd == AT_FDCWD) return vfs_getattr(&get_current_process()->fs->cwd, st);
        sys_file_t *sf = sys_file_get(dirfd);

        if (!sf) return -EBADF;
        rc = (sf->vfs_file->flags & O_PATH) && sf->vfs_file->path.dentry ? vfs_getattr(&sf->vfs_file->path, st)
                                                                          : vfs_fstat(sf->vfs_file, st);
        sys_file_put(sf);
        return rc;
    }
    int nfd;

    if ((flags & AT_SYMLINK_NOFOLLOW) && procfs_fd_name(name, &nfd) && !strncmp(name, "/proc/", 6)) {     /* the magic link itself */
        char tgt[64];
        long len = procfs_readlink(name, tgt, sizeof tgt);

        kfree(name);
        if (len < 0) return len;
        memset(st, 0, sizeof *st);
        st->st_mode = S_IFLNK | 0777;
        st->st_nlink = 1;
        st->st_size = len;
        st->st_ino = 3000 + (uint64_t)nfd;
        return 0;
    }
    if ((flags & AT_SYMLINK_NOFOLLOW) == 0 && procfs_fd_name(name, &nfd)) {      /* /dev/fd/N: the descriptor's own file */
        sys_file_t *sf = sys_file_get(nfd);

        kfree(name);
        if (!sf) return -ENOENT;
        rc = vfs_fstat(sf->vfs_file, st);
        sys_file_put(sf);
        return rc;
    }
    rc = base_get(dirfd, name, &b);
    if (!rc) { rc = vfs_stat_at(b.start, name, follow(flags), st); base_put(&b); }
    kfree(name);
    return rc;
}

static long put_stat(uintptr_t buf, const struct kstat *st) {
    return copy_to_user((void *)buf, st, sizeof(*st)) ? -EFAULT : 0;
}

long sc_newfstatat(int dirfd, uintptr_t path, uintptr_t buf, uint32_t flags) {
    struct kstat st;
    long rc;

    if (flags & ~(uint32_t)(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT)) return -EINVAL;
    rc = stat_common(dirfd, path, flags, &st);
    return rc ? rc : put_stat(buf, &st);
}

long sc_stat(uintptr_t path, uintptr_t buf)  { return sc_newfstatat(AT_FDCWD, path, buf, 0); }
long sc_lstat(uintptr_t path, uintptr_t buf) { return sc_newfstatat(AT_FDCWD, path, buf, AT_SYMLINK_NOFOLLOW); }

long sc_fstat(uint32_t fd, uintptr_t buf) {
    struct kstat st;
    int err = sys_fstat((int)fd, &st);

    return err ? err : put_stat(buf, &st);
}

struct statx_ts { int64_t tv_sec; uint32_t tv_nsec; int32_t pad; };
struct statx {
    uint32_t stx_mask, stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink, stx_uid, stx_gid;
    uint16_t stx_mode, pad1;
    uint64_t stx_ino, stx_size, stx_blocks, stx_attributes_mask;
    struct statx_ts stx_atime, stx_btime, stx_ctime, stx_mtime;
    uint32_t stx_rdev_major, stx_rdev_minor, stx_dev_major, stx_dev_minor;
    uint64_t stx_mnt_id;
    uint32_t stx_dio_mem_align, stx_dio_offset_align;
    uint64_t spare[12];
};
_Static_assert(sizeof(struct statx) == 256, "struct statx");

#define STATX_BASIC_STATS 0x7ffu
#define STATX__RESERVED   0x80000000u

static uint32_t dev_major(uint64_t d) { return (uint32_t)(((d >> 8) & 0xfff) | ((d >> 32) & ~0xfffu)); }
static uint32_t dev_minor(uint64_t d) { return (uint32_t)((d & 0xff) | ((d >> 12) & ~0xffu)); }

long sc_statx(int dirfd, uintptr_t path, uint32_t flags, uint32_t mask, uintptr_t ubuf) {
    struct kstat st;
    struct statx sx;
    long rc;

    if (flags & ~(uint32_t)(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_STATX_SYNC_MASK)) return -EINVAL;
    if ((flags & AT_STATX_SYNC_MASK) == AT_STATX_SYNC_MASK || (mask & STATX__RESERVED)) return -EINVAL;
    rc = stat_common(dirfd, path, flags, &st);
    if (rc) return rc;
    memset(&sx, 0, sizeof(sx));
    sx.stx_mask = STATX_BASIC_STATS;
    sx.stx_blksize = (uint32_t)st.st_blksize;
    sx.stx_nlink = (uint32_t)st.st_nlink;
    sx.stx_uid = st.st_uid;
    sx.stx_gid = st.st_gid;
    sx.stx_mode = (uint16_t)st.st_mode;
    sx.stx_ino = st.st_ino;
    sx.stx_size = (uint64_t)st.st_size;
    sx.stx_blocks = (uint64_t)st.st_blocks;
    sx.stx_atime = (struct statx_ts){ st.st_atime, (uint32_t)st.st_atime_nsec, 0 };
    sx.stx_ctime = (struct statx_ts){ st.st_ctime, (uint32_t)st.st_ctime_nsec, 0 };
    sx.stx_mtime = (struct statx_ts){ st.st_mtime, (uint32_t)st.st_mtime_nsec, 0 };
    sx.stx_rdev_major = dev_major(st.st_rdev);
    sx.stx_rdev_minor = dev_minor(st.st_rdev);
    sx.stx_dev_major = dev_major(st.st_dev);
    sx.stx_dev_minor = dev_minor(st.st_dev);
    return copy_to_user((void *)ubuf, &sx, sizeof(sx)) ? -EFAULT : 0;
}

long sc_statfs(uintptr_t path, uintptr_t buf) {
    struct kstatfs st;
    struct base b;
    char *name;
    int rc = getname(path, false, &name);

    if (rc) return rc;
    rc = base_get(AT_FDCWD, name, &b);
    if (!rc) { rc = vfs_statfs_at(b.start, name, &st); base_put(&b); }
    kfree(name);
    return rc ? rc : copy_to_user((void *)buf, &st, sizeof(st)) ? -EFAULT : 0;
}

long sc_fstatfs(uint32_t fd, uintptr_t buf) {
    struct kstatfs st;
    long err;

    { sys_file_t *sf = sys_file_get((int)fd); if (!sf) return -EBADF; err = vfs_fstatfs(sf->vfs_file, &st); sys_file_put(sf); }
    return err ? err : copy_to_user((void *)buf, &st, sizeof(st)) ? -EFAULT : 0;
}

long sc_getdents64(uint32_t fd, uintptr_t buf, size_t count) {
    size_t len = count < IO_CHUNK ? count : IO_CHUNK;
    char *kbuf = kmalloc(len ? len : 1);
    long r;

    if (!kbuf) return -ENOMEM;
    memset(kbuf, 0, len ? len : 1);                     /* record padding must not carry stale heap bytes */
    {
        sys_file_t *sf = sys_file_get((int)fd);

        r = sf ? vfs_getdents64(sf->vfs_file, kbuf, len) : -EBADF;
        if (sf) sys_file_put(sf);
    }
    if (r > 0 && copy_to_user((void *)buf, kbuf, r) != 0) r = -EFAULT;
    kfree(kbuf);
    return r;
}
