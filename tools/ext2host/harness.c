/* Kernel side of the ext2 user-space harness: a fake process and disk, and plain-typed wrappers over the VFS. */
#include <kernel/drivers/storage/disk.h>
#include <kernel/fs/ext2.h>
#include <kernel/fs/vfs/fs_init.h>
#include <kernel/fs/vfs/pipe.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/process/process.h>
#include <kernel/process/rlimit.h>
#include <kernel/process/signal.h>

extern int host_disk_open(const char *path, unsigned long *sectors);
extern int host_disk_rw(unsigned long lba, void *buf, unsigned long nsec, int write);
extern int host_disk_flush(void);

static disk_t g_disk;
static pcb_t g_proc = { .caps = { .effective = CAP_ALL } };
static tgroup_t g_tg;
static struct fs_info g_fs;
#define MAXF 64
static file_t *g_files[MAXF];

pcb_t *get_current_process(void) { return &g_proc; }
bool capable(int cap) { (void)cap; return true; }
bool cred_in_group(uint32_t gid) { return !gid; }
bool cred_has_group(const struct pcb *p, uint32_t gid) { (void)p; (void)gid; return false; }
void ext2_debug_start(struct ext2_sb_info *sbi) { (void)sbi; }
void signal_send(struct pcb *p, int sig) { (void)p; (void)sig; }
void signal_send_thread(struct pcb *p, int sig) { (void)p; (void)sig; }
void mm_file_before_read(struct file *f) { (void)f; }
void mm_file_after_write(struct file *f, uint64_t pos, int64_t n) { (void)f; (void)pos; (void)n; }
/* The file mapping cache (memory/mapcache.c) is not part of the harness: no file is ever mapped here. */
void mc_flush_all(void) {}
void mc_close_idle(void) {}
void fs_flush_soon(void) {}
void mc_before_io(struct file *f) { (void)f; }
void mc_after_write(struct file *f, uint64_t pos, int64_t n) { (void)f; (void)pos; (void)n; }
void mc_truncate(struct inode *ino, uint64_t size) { (void)ino; (void)size; }
bool mc_has_dirty(const struct inode *ino) { (void)ino; return false; }
void mc_close_inode(struct inode *ino) { (void)ino; }
void mc_free(struct inode *ino) { (void)ino; }
void xattr_free(struct inode *i) { (void)i; }
unsigned long g_xattr_loads, g_xattr_max_len;          /* what the driver handed to the VFS list (xattr_probe) */
int xattr_load(struct inode *i, const char *n, const void *v, size_t l) { (void)i; (void)n; (void)v; g_xattr_loads++; if (l > g_xattr_max_len) g_xattr_max_len = l; return 0; }
int xattr_each(struct inode *i, int (*fn)(void *, const char *, const void *, size_t), void *c) { (void)i; (void)fn; (void)c; return 0; }
int pipe_fifo_open(struct inode *i, int flags, vnode_t *v) { (void)i; (void)flags; (void)v; return -ENXIO; }
int devfs_open_rdev(uint32_t rdev, vnode_t *v) { (void)rdev; (void)v; return -ENXIO; }
struct inode *legacy_root_inode(struct super_block *sb) { (void)sb; return NULL; }
struct disk *fs_disk(const char *name) { (void)name; return &g_disk; }

unsigned long g_waits;                  /* times the kernel would have slept for the disk: a command, a batch, a flush */
int disk_flush(disk_t *d) { (void)d; g_waits++; return host_disk_flush(); }
int disk_read_raw_sectors(disk_t *d, uint64_t lba, void *buf, size_t n) { (void)d; return host_disk_rw(lba, buf, n, 0); }
unsigned long g_commands;               /* disk_rw_sg calls: what the kernel sends to the disk as one command each */

static int rw_sg(uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write) {
    g_commands++;
    for (unsigned i = 0; i < nseg; i++) {
        if (host_disk_rw(lba, segs[i].buf, segs[i].sectors, write)) return BLOCK_ERR_IO;
        lba += segs[i].sectors;
    }
    return 0;
}

int disk_rw_sg(disk_t *d, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write) {
    (void)d;
    g_waits++;
    return rw_sg(lba, segs, nseg, write);
}

/* A batch is done at once, command by command, in the order it was started: the crash checker cuts that sequence and
 * also tries the writes between two flushes in other orders, which is all a batch allows a disk to do. */
int disk_batch_add(disk_t *d, blk_batch_t *b, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write) {
    int rc;

    (void)d;
    if (b->n == BLK_BATCH_MAX) { g_waits++; b->n = 0; }
    b->n++;
    rc = rw_sg(lba, segs, nseg, write);
    if (rc && !b->rc) b->rc = rc;
    return rc;
}

int disk_batch_wait(disk_t *d, blk_batch_t *b) {
    int rc = b->rc;

    (void)d;
    if (b->n) g_waits++;
    b->rc = 0;
    b->n = 0;
    return rc;
}

struct hstat { unsigned long long ino, nlink, mode, uid, gid, size, blocks, rdev; };

int k_mount(const char *img, const char *opts) {
    unsigned long sectors;
    if (host_disk_open(img, &sectors)) return -1;
    g_disk.blk_dev.sector_size = 512;
    g_disk.blk_dev.total_sectors = sectors;
    g_disk.initialized = true;
    vfs_init();
    if (ext2_init()) return -2;
    int rc = vfs_mount("/", "ext2", "vda", opts);
    if (rc) return rc;
    g_proc.tg = &g_tg;
    g_proc.fs = &g_fs;
    g_fs.refs = 1;
    g_fs.cwd = vfs_root;
    path_get(&g_fs.cwd);
    g_fs.umask = 022;
    for (int i = 0; i < RL_COUNT; i++) g_tg.rlim[i].cur = g_tg.rlim[i].max = RLIM_INFINITY;
    return 0;
}

void k_sync(void) { vfs_sync(); }
void k_shutdown(void) { vfs_shutdown(); }
void k_set_user(unsigned uid, unsigned gid) { g_proc.uid[0] = g_proc.uid[1] = uid; g_proc.gid[0] = g_proc.gid[1] = gid; }
void k_set_umask(unsigned m) { g_fs.umask = m; }

int k_open(const char *path, int flags, unsigned mode) {
    for (int i = 0; i < MAXF; i++) {
        if (g_files[i]) continue;
        int rc = vfs_open(path, flags, mode, &g_files[i]);
        if (rc < 0) { g_files[i] = NULL; return rc; }
        return i;
    }
    return -24;
}
int k_close(int h) { int rc = vfs_close(g_files[h]); g_files[h] = NULL; return rc; }
long k_pread(int h, void *b, unsigned long n, long off) { return vfs_pread(g_files[h], b, n, off); }
long k_pwrite(int h, const void *b, unsigned long n, long off) { return vfs_pwrite(g_files[h], b, n, off); }
int k_ftruncate(int h, long len) { return vfs_ftruncate(g_files[h], len); }
int k_fsync(int h) { return vfs_fsync(g_files[h]); }
int k_getdents(int h, void *b, unsigned long n) { return vfs_getdents64(g_files[h], b, n); }

static void conv(struct hstat *o, const struct kstat *s) {
    o->ino = s->st_ino; o->nlink = s->st_nlink; o->mode = s->st_mode; o->uid = s->st_uid; o->gid = s->st_gid;
    o->size = s->st_size; o->blocks = s->st_blocks; o->rdev = s->st_rdev;
}
int k_stat(const char *path, int follow, struct hstat *o) {
    struct kstat s;
    int rc = vfs_stat_at(NULL, path, follow ? 1 : 0, &s);
    if (!rc) conv(o, &s);
    return rc;
}
int k_fstat(int h, struct hstat *o) {
    struct kstat s;
    int rc = vfs_fstat(g_files[h], &s);
    if (!rc) conv(o, &s);
    return rc;
}
int k_statfs(const char *path, unsigned long long *out) {
    struct kstatfs s;
    int rc = vfs_statfs_at(NULL, path, &s);
    if (!rc) { out[0] = s.f_bsize; out[1] = s.f_blocks; out[2] = s.f_bfree; out[3] = s.f_bavail; out[4] = s.f_files; out[5] = s.f_ffree; }
    return rc;
}
int k_mkdir(const char *p, unsigned m) { return vfs_mkdir_at(NULL, p, m); }
int k_mknod(const char *p, unsigned m, unsigned rdev) { return vfs_mknod_at(NULL, p, m, rdev); }
int k_unlink(const char *p) { return vfs_unlink_at(NULL, p, false); }
int k_rmdir(const char *p) { return vfs_unlink_at(NULL, p, true); }
int k_rename(const char *a, const char *b) { return vfs_rename_at(NULL, a, NULL, b, 0); }
int k_link(const char *a, const char *b) { return vfs_link_at(NULL, a, NULL, b, false); }
int k_symlink(const char *t, const char *p) { return vfs_symlink_at(t, NULL, p); }
int k_readlink(const char *p, char *b, unsigned long n) { return vfs_readlink_at(NULL, p, b, n); }
