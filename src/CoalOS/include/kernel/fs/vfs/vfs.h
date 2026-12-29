/**
 * @file vfs.h
 * @brief Virtual file system: inodes, dentries, mounts, path walk and the file API.
 *
 * Objects:
 *  - struct inode: a file system object (type, mode, owner, times, size, link count) with per-file-system
 *    inode_ops. Reference counted; freed through ops->evict.
 *  - struct dentry: a name in a directory, pointing at an inode. Reference counted. A dentry holds a
 *    reference on its parent, so a cached path can never lose a component. File systems that keep their
 *    whole tree in memory (tmpfs) pin their dentries; the others are cached on an LRU and rebuilt by lookup.
 *  - struct mount: a file system instance attached to a dentry of another one. Path walks cross mount points.
 *  - struct path: a (mount, dentry) pair; open files, the working directory and *at calls hold one.
 *  - file_t: an open file description: path, offset, flags and a vnode with the driver's per-open operations.
 *
 * Locking: one spinlock (dcache_lock) guards dentry and mount reference counts, the dentry hash and the child
 * lists. A directory's inode->lock (sleeping mutex) serialises changes to that directory and slow lookups in it;
 * cross-directory renames also take vfs_rename_lock. Lock order: rename lock, parent directory, child, then the
 * spinlock. Nothing sleeps under the spinlock.
 *
 * All functions return 0/positive on success and a negative Linux errno on failure.
 */
#ifndef VFS_H
#define VFS_H

#include <kernel/core/types.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/sync/mutex.h>

#define VFS_PATH_MAX   4096     /* longest accepted path, incl. NUL (Linux PATH_MAX) */
#define VFS_NAME_MAX   255
#define VFS_SYMLOOP    40       /* symbolic links followed per lookup */

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define SEEK_DATA 3
#define SEEK_HOLE 4

/* open(2) flags, Linux x86_64 values */
#define O_ACCMODE   0x0003
#define O_RDONLY    0x0000
#define O_WRONLY    0x0001
#define O_RDWR      0x0002
#define O_CREAT     0x0040
#define O_EXCL      0x0080
#define O_NOCTTY    0x0100
#define O_TRUNC     0x0200
#define O_APPEND    0x0400
#define O_NONBLOCK  0x0800
#define O_DSYNC     0x1000
#define O_ASYNC     0x2000
#define O_DIRECT    0x4000
#define O_LARGEFILE 0x8000
#define O_DIRECTORY 0x10000
#define O_NOFOLLOW  0x20000
#define O_NOATIME   0x40000
#define O_CLOEXEC   02000000
#define O_SYNC      04010000
#define O_PATH      010000000
#define O_TMPFILE   (020000000 | O_DIRECTORY)

#ifndef S_IFMT
#define S_IFMT   0170000
#define S_IFDIR  0040000
#define S_IFCHR  0020000
#define S_IFBLK  0060000
#define S_IFREG  0100000
#define S_IFIFO  0010000
#define S_IFLNK  0120000
#define S_IFSOCK 0140000
#define S_ISUID  04000
#define S_ISGID  02000
#define S_ISVTX  01000
#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#define S_ISBLK(m)  (((m) & S_IFMT) == S_IFBLK)
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#endif

/* poll(2) event bits, Linux values */
#define POLLIN   0x0001
#define POLLPRI  0x0002
#define POLLOUT  0x0004
#define POLLERR  0x0008
#define POLLHUP  0x0010
#define POLLNVAL 0x0020
#define POLLRDNORM 0x0040
#define POLLWRNORM 0x0100
#define POLLRDHUP 0x2000

#define DT_UNKNOWN 0
#define DT_FIFO    1
#define DT_CHR     2
#define DT_DIR     4
#define DT_BLK     6
#define DT_REG     8
#define DT_LNK     10
#define DT_SOCK    12

/* access permission bits asked of inode_permission() */
#define MAY_EXEC  1
#define MAY_WRITE 2
#define MAY_READ  4

#define AT_REMOVEDIR        0x200
#define AT_SYMLINK_FOLLOW   0x400
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_EACCESS          0x200
#define AT_NO_AUTOMOUNT     0x800
#define AT_STATX_SYNC_MASK  0x6000

#define RENAME_NOREPLACE 1
#define RENAME_EXCHANGE  2
#define RENAME_WHITEOUT  4

#define FALLOC_FL_KEEP_SIZE  1
#define FALLOC_FL_PUNCH_HOLE 2
#define FALLOC_FL_ZERO_RANGE 0x10

/** Layout of Linux x86_64 struct stat (144 bytes; what stat/fstat copy to user). */
struct kstat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    int64_t  st_size;
    int64_t  st_blksize;
    int64_t  st_blocks;
    int64_t  st_atime, st_atime_nsec;
    int64_t  st_mtime, st_mtime_nsec;
    int64_t  st_ctime, st_ctime_nsec;
    int64_t  __unused[3];
};

/** Layout of Linux x86_64 struct statfs (120 bytes). */
struct kstatfs {
    int64_t  f_type, f_bsize;
    uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    int32_t  f_fsid[2];
    int64_t  f_namelen, f_frsize, f_flags, f_spare[4];
};

/** Layout of Linux struct linux_dirent64 (getdents64 records). */
struct linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
} __attribute__((packed));

/** One directory entry as produced by a driver's readdir. */
struct vfs_dirent {
    uint64_t ino;
    uint8_t  type;                      /* DT_* */
    char     name[VFS_NAME_MAX + 1];
};

struct ktime { int64_t sec; int64_t nsec; };

typedef struct vfs_driver vfs_driver_t;
struct super_block;
struct inode;
struct dentry;
struct mount;
struct file_lock;

struct path {
    struct mount  *mnt;
    struct dentry *dentry;
};

/** An open object inside a file system, with the driver that serves its data operations. */
typedef struct vnode {
    void         *data;                 /* driver private */
    vfs_driver_t *fs_driver;
    struct inode *inode;                /* NULL for pipes and sockets */
    struct dentry *dentry;              /* directory being read, valid while the file is open */
    uint32_t      type;                 /* S_IFDIR / S_IFREG / ... */
} vnode_t;

/** An open file description: offset and flags on top of a vnode. */
typedef struct file {
    vnode_t *vnode;
    uint32_t flags;                     /* open flags */
    off_t    offset;
    struct path path;                   /* empty for pipes and sockets */
    mutex_t  pos_lock;                  /* serialises offset updates of regular files and directories */
    struct file_lock *flock;            /* the flock(2) lock this description holds */
} file_t;

/* inode attributes changed through setattr */
#define ATTR_MODE   0x01
#define ATTR_UID    0x02
#define ATTR_GID    0x04
#define ATTR_SIZE   0x08
#define ATTR_ATIME  0x10
#define ATTR_MTIME  0x20
#define ATTR_KILL_SUID 0x40             /* drop setuid and setgid */
#define ATTR_TOUCH  0x80                /* the times mean "now": the owner or anyone with write access may ask */

struct iattr {
    unsigned valid;
    uint32_t mode, uid, gid;
    int64_t  size;
    struct ktime atime, mtime;
};

/** Per-file-system inode operations. dir inode locks are held by the caller where noted. */
struct inode_ops {
    /** Find name in dir (dir->inode->lock held); *out gets a new reference or -ENOENT. NULL: the dentry tree is the truth. */
    int (*lookup)(struct dentry *dir, const char *name, struct inode **out);
    int (*create)(struct inode *dir, struct dentry *d, mode_t mode);
    int (*mkdir)(struct inode *dir, struct dentry *d, mode_t mode);
    int (*mknod)(struct inode *dir, struct dentry *d, mode_t mode, uint32_t rdev);
    int (*symlink)(struct inode *dir, struct dentry *d, const char *target);
    int (*link)(struct dentry *old, struct inode *dir, struct dentry *d);
    int (*unlink)(struct inode *dir, struct dentry *d);
    int (*rmdir)(struct inode *dir, struct dentry *d);
    int (*rename)(struct inode *odir, struct dentry *od, struct inode *ndir, struct dentry *nd, unsigned flags);
    int (*readlink)(struct dentry *d, char *buf, size_t size);      /* bytes copied, no NUL */
    int (*getattr)(struct dentry *d, struct kstat *st);
    int (*setattr)(struct dentry *d, const struct iattr *ia);
    /** Open the object: fill v (data, type, driver). */
    int (*open)(struct dentry *d, int flags, vnode_t *v);
    void (*evict)(struct inode *i);                                 /* last reference gone */
    /** Takes over the caller's reference to a file without names (nlink == 0); the caller holds no locks. The driver drops
     *  the reference when its own write-back no longer holds the file, so that a caller who was the last user finds the
     *  file's blocks and inode free when this returns. NULL: iput(). */
    void (*put_deleted)(struct inode *i);
    /** The attribute list of i changed (i->lock held): make it durable. NULL: it lives in memory only. */
    int (*xattr_commit)(struct inode *i);
};

#define SB_PERMISSIVE 1u                /* no owner or mode enforcement (FAT, devfs, procfs) */
#define SB_NOCACHE    2u                /* forget unreferenced dentries at once (procfs) */
#define SB_PINNED     4u                /* dentries are the directory: tmpfs */
#define SB_RDONLY     8u
#define SB_XATTR      32u               /* extended attributes are kept (in the inode, by xattr.c) */
#define SB_LEGACY     16u               /* path-based driver: attributes come from the driver on every stat */

struct super_block {
    vfs_driver_t *drv;
    void         *ctx;                  /* driver private (mount()'s result) */
    struct dentry *root;
    unsigned      flags;
    uint32_t      dev;                  /* st_dev */
    uint64_t      next_ino;
    uint64_t      maxbytes;             /* largest file */
};

struct inode {
    int           refs;
    struct super_block *sb;
    const struct inode_ops *ops;
    uint64_t      ino;
    uint32_t      mode;                 /* S_IF* | permission bits */
    uint32_t      uid, gid;
    uint32_t      nlink;
    uint32_t      rdev;
    int64_t       size;
    struct ktime  atime, mtime, ctime;
    void         *priv;                 /* file system private */
    mutex_t       lock;
    struct file_lock *locks;            /* flock and record locks (flock.c), guarded by flock_lock */
    void         *sock;                 /* bound AF_UNIX socket of an S_IFSOCK inode */
    void         *fifo;                 /* pipe state of an S_IFIFO inode while it is open */
    struct xattr *xattrs;               /* extended attributes (xattr.c), guarded by the inode lock */
    struct pcache *pc;                  /* page cache of a mapped regular file (pagecache.c) */
};

#define D_PIN    1u                     /* the tree holds a reference (tmpfs) */
#define D_HASHED 2u                     /* findable by name */
#define D_LRU    4u                     /* on the unused list */

struct dentry {
    int            refs;
    unsigned       flags;
    struct dentry *parent;              /* NULL for the root of a file system */
    struct inode  *inode;               /* NULL while a create is in progress */
    struct super_block *sb;
    char          *name;
    uint32_t       hash;
    struct dentry *hnext;               /* hash chain */
    struct dentry *child, *child_tail;  /* children in creation order (tmpfs readdir) */
    struct dentry *sib_next, *sib_prev;
    struct dentry *lru_next, *lru_prev;
    uint64_t       seq;                 /* creation order, the readdir cookie */
    struct mount  *mounted;             /* a file system is mounted here */
};

struct mount {
    struct mount  *parent;              /* NULL for the root */
    struct dentry *mountpoint;
    struct super_block *sb;
    struct dentry *root;
    int            refs;                /* paths (open files, working directories) inside it */
    int            syncers;             /* sync and shutdown calls into its file system right now (dcache_lock) */
    bool           used;
    bool           dying;
    char           path[48];            /* for /proc/mounts */
    char           dev[16];
    char           opts[48];
};

/** Name and parent of a lookup that stops one component early. */
enum last_type { LAST_NORM, LAST_ROOT, LAST_DOT, LAST_DOTDOT };

#define LOOKUP_FOLLOW    1u             /* follow a symbolic link in the last component */
#define LOOKUP_PARENT    2u             /* stop before the last component */
#define LOOKUP_DIRECTORY 4u             /* the result must be a directory */
#define LOOKUP_EMPTY     8u             /* an empty path names the start */

struct nameidata {
    struct path    path;                /* result, or the parent directory with LOOKUP_PARENT */
    enum last_type type;
    bool           trailing_slash;
    char           last[VFS_NAME_MAX + 1];
    unsigned       flags;
    int            links;               /* symbolic links followed so far */
};

/**
 * Driver operations on open files, plus the entry points of a path-based legacy file system (FAT, devfs, procfs).
 * A native file system (tmpfs) supplies inode_ops through `root_ops` and uses only the open-file operations here.
 * Data operations take an explicit position; the VFS owns file->offset. Paths handed to a legacy driver are
 * relative to its mount point and start with '/'.
 */
#define FAST_BACK (-4096L)      /* a call without the big kernel lock gives up: do it under the lock (syscall_fast.h); no errno value */

struct vfs_driver {
    const char *fs_name;
    uint32_t magic;                                 /* statfs f_type */
    /** Space figures of the file system; without it statfs reports 0 blocks. */
    int   (*statfs)(void *fs, struct kstatfs *st);
    /** device and mount options; native file systems fill *native with their root inode instead of returning a legacy context. */
    void *(*mount)(const char *device, const char *opts);
    int   (*unmount)(void *fs);                     /* -EBUSY if still in use */
    /** Legacy: open or create. Must honour O_CREAT/O_EXCL; fills v->data and v->type. */
    int   (*open)(void *fs, const char *path, int flags, mode_t mode, vnode_t *v);
    int   (*close)(vnode_t *v);
    ssize_t (*read)(vnode_t *v, off_t pos, void *buf, size_t len);
    /** Optional: the same read to a user buffer without the big kernel lock (syscall_fast.h), or FAST_BACK. */
    long  (*read_fast)(vnode_t *v, off_t pos, void *ubuf, size_t len);
    ssize_t (*write)(vnode_t *v, off_t pos, const void *buf, size_t len);
    /** Returns 1 and advances *pos for each entry, 0 at the end. */
    int   (*readdir)(vnode_t *dir, off_t *pos, struct vfs_dirent *out);
    int   (*getattr)(vnode_t *v, struct kstat *st);
    int   (*truncate)(vnode_t *v, off_t len);
    int   (*fallocate)(vnode_t *v, int mode, off_t off, off_t len);
    int   (*fsync)(vnode_t *v);
    int   (*sync)(void *fs);                        /* flush the whole file system */
    void  (*shutdown)(void *fs);                    /* power-off: flush, leave the volume marked clean, accept no more changes */
    int   (*ioctl)(vnode_t *v, uint32_t cmd, void *arg);
    int   (*utime)(vnode_t *v, uint32_t atime, uint32_t mtime);
    /** Store the permission bits the file system can represent. */
    int   (*chmod)(vnode_t *v, mode_t mode);
    void  (*set_nonblock)(vnode_t *v, bool on);     /* fcntl(F_SETFL) changed O_NONBLOCK */
    /** Readiness: POLLIN/POLLOUT/POLLHUP bits. Must not block. Without it a file is always ready. */
    uint32_t (*poll)(vnode_t *v);
    /** Optional: a counter that changes whenever something happened that could make the file newly ready (edge-triggered epoll
     *  reports a ready file again only when it changed; without it any wake-up in the system counts). */
    uint64_t (*poll_seq)(vnode_t *v);
    int   (*unlink)(void *fs, const char *path);
    int   (*mkdir)(void *fs, const char *path, mode_t mode);
    int   (*rmdir)(void *fs, const char *path);
    int   (*rename)(void *fs, const char *from, const char *to);
    /** Native: build the file system and return its root inode. Replaces mount(). */
    struct inode *(*mount_native)(struct super_block *sb, const char *device, const char *opts);
    void  (*kill_sb)(struct super_block *sb);
    unsigned sb_flags;                              /* SB_* flags for file systems of this driver */
    uint64_t maxbytes;                              /* largest file; 0: no limit */
};

/* ---- Registration and mounting ---- */
void vfs_init(void);
int  vfs_register_driver(vfs_driver_t *drv);
/** Mounts fs_name on the directory target (an absolute path; "/" for the root). */
int  vfs_mount(const char *target, const char *fs_name, const char *device, const char *opts);
void vfs_mount_log_quiet(void);       /* after the boot mounts: mount(2) and umount(2) no longer log at INFO */
int  vfs_umount(const char *target);
void vfs_sync(void);
/** Next live mount at or after *cursor (advanced past it); false when there are no more. For /proc/mounts. */
bool vfs_mount_next(unsigned *cursor, const char **path, const char **dev, const char **fs_name, const char **opts);
void vfs_shutdown(void);

/* ---- Objects ---- */
struct inode  *inode_alloc(struct super_block *sb, const struct inode_ops *ops, uint32_t mode);
void           iput(struct inode *i);
/** iput() in two steps, for a driver that must drop a reference under a lock of its own: inode_unref() only counts down and
 *  says whether that was the last reference; inode_destroy() then ends the inode (the driver's evict and the memory). */
bool           inode_unref(struct inode *i);
void           inode_destroy(struct inode *i);
/** iput() by a caller that holds no locks and may have been the last user of a deleted file (unlink, rename over a file,
 *  the last close): the driver gets the chance to finish the deletion before the caller returns (inode_ops.put_deleted). */
void           iput_settled(struct inode *i);
static inline struct inode *iget(struct inode *i) { __atomic_add_fetch(&i->refs, 1, __ATOMIC_RELAXED); return i; }
struct dentry *d_alloc(struct dentry *parent, const char *name, size_t len);     /* unhashed, no inode; one reference */
void           d_instantiate(struct dentry *d, struct inode *i, bool pin);       /* attach the inode and make d findable */
struct dentry *dget(struct dentry *d);
void           dput(struct dentry *d);
void           d_delete(struct dentry *d);                                       /* unhash after unlink or rmdir */
void           d_move(struct dentry *d, struct dentry *newparent, const char *name);
struct dentry *d_lookup(struct dentry *parent, const char *name, size_t len);    /* cached child, referenced */
uint64_t       vfs_anon_ino(const vnode_t *v);                                   /* st_ino of a file without an inode */
int            d_path(const struct path *p, char *buf, size_t size);             /* absolute path; -ENOENT if deleted */
void           path_get(const struct path *p);
void           path_put(struct path *p);
static inline bool d_is_dir(const struct dentry *d) { return d->inode && S_ISDIR(d->inode->mode); }
void           ktime_now(struct ktime *t);

/* ---- Path walk and permissions ---- */
extern struct path vfs_root;            /* the root directory every process sees */
extern mutex_t vfs_rename_lock;
/** From now on nobody opens the file `path` for writing or truncates it (ETXTBSY). One file at a time; its inode stays in memory. */
void vfs_deny_write(const char *path);
int  vfs_walk(const struct path *start, const char *name, unsigned flags, struct nameidata *nd);
int  vfs_lookup_child(struct path *dir, const char *name, size_t len, struct dentry **out);
/* Extended attributes. Names are complete ("user.x"); sizes follow getxattr(2): size 0 asks for the length, ERANGE if too small. */
#define XATTR_CREATE  1
#define XATTR_REPLACE 2
long vfs_getxattr(struct inode *i, const char *name, void *buf, size_t size);
long vfs_setxattr(struct inode *i, const char *name, const void *val, size_t len, int flags);
long vfs_listxattr(struct inode *i, char *buf, size_t size);
long vfs_removexattr(struct inode *i, const char *name);
void xattr_free(struct inode *i);
/** For a file system that stores the attributes: put one on the list without checks or commit (loading), or visit them all. */
int xattr_load(struct inode *i, const char *name, const void *val, size_t len);
int xattr_each(struct inode *i, int (*fn)(void *ctx, const char *name, const void *val, size_t len), void *ctx);

int  inode_permission(const struct inode *i, int mask);
int  inode_permission_real(const struct inode *i, int mask);       /* with the real ids, for access(2) */
bool fs_is_root(void);                                             /* the caller is privileged */
uint32_t fs_uid(void);
uint32_t fs_gid(void);
void follow_up(struct path *p);                                    /* one step towards the root, crossing mounts */

/* ---- Files ---- */
/** open(2): start is the base of a relative name (NULL: the working directory). */
int     vfs_open_at(const struct path *start, const char *name, int flags, mode_t mode, file_t **out);
/** Kernel-internal open of an absolute path. */
int     vfs_open(const char *path, int flags, mode_t mode, file_t **out);
int     vfs_close(file_t *f);
/** Opens the file at `p` (which keeps its own references) with the given flags and the usual permission checks. */
int     vfs_open_path(const struct path *p, int flags, file_t **out);
ssize_t vfs_read(file_t *f, void *buf, size_t len);
ssize_t vfs_write(file_t *f, const void *buf, size_t len);
ssize_t vfs_pread(file_t *f, void *buf, size_t len, off_t pos);
ssize_t vfs_pwrite(file_t *f, const void *buf, size_t len, off_t pos);
off_t   vfs_lseek(file_t *f, off_t off, int whence);
int     vfs_getdents64(file_t *f, void *buf, size_t len);
int     vfs_fstat(file_t *f, struct kstat *st);
int     vfs_fstatfs(file_t *f, struct kstatfs *st);
int     vfs_ftruncate(file_t *f, off_t len);
int     vfs_fallocate(file_t *f, int mode, off_t off, off_t len);
int     vfs_fsync(file_t *f);
int     vfs_ioctl(file_t *f, uint32_t cmd, void *arg);
uint32_t vfs_poll(file_t *f);
int     vfs_fsetattr(file_t *f, const struct iattr *ia);
bool    vfs_file_is_seekable(const file_t *f);

/* ---- Namespace operations (name relative to start; NULL start: the working directory) ---- */
int  vfs_stat_at(const struct path *start, const char *name, unsigned lookup, struct kstat *st);
int  vfs_statfs_at(const struct path *start, const char *name, struct kstatfs *st);
int  vfs_mkdir_at(const struct path *start, const char *name, mode_t mode);
int  vfs_mknod_at(const struct path *start, const char *name, mode_t mode, uint32_t rdev);
int  vfs_symlink_at(const char *target, const struct path *start, const char *name);
int  vfs_link_at(const struct path *ostart, const char *oname, const struct path *nstart, const char *nname, bool follow);
int  vfs_unlink_at(const struct path *start, const char *name, bool rmdir);
int  vfs_rename_at(const struct path *ostart, const char *oname, const struct path *nstart, const char *nname, unsigned flags);
int  vfs_readlink_at(const struct path *start, const char *name, char *buf, size_t size);
int  vfs_setattr_at(const struct path *start, const char *name, unsigned lookup, const struct iattr *ia);
int  vfs_access_at(const struct path *start, const char *name, int mask, unsigned lookup, bool effective);
int  vfs_chdir_path(const struct path *p);
int  vfs_getattr(const struct path *p, struct kstat *st);
int  vfs_setattr(struct dentry *d, const struct iattr *ia);        /* permission checks done by the caller */
int  vfs_notify_change(struct dentry *d, const struct iattr *ia);  /* with the owner and mode rules of chmod, chown, utimes, truncate */

/** Seconds since the Unix epoch used for new timestamps. */
uint32_t vfs_time(void);

/** Creates the S_IFCHR vnode of a registered device number (tmpfs device nodes). */
int  devfs_open_rdev(uint32_t rdev, vnode_t *v);

/** Fills the common fields of st from an inode. */
void inode_getattr(const struct inode *i, struct kstat *st);
void inode_touch(struct inode *i, bool mtime);        /* now: mtime and ctime, or ctime only */

#endif /* VFS_H */
