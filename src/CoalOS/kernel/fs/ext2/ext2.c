/**
 * @file ext2.c
 * @brief ext2 volume: mount and unmount, the superblock, flushing and the driver registration.
 *
 * Supported: revisions 0 and 1, 1/2/4 KiB blocks, 128-byte and larger inodes, sparse_super, filetype directory
 * entries, large_file and extended attributes (one block per inode, ext2_xattr.c). A volume with any other
 * incompatible feature is refused; one with an unknown read-only compatible feature is mounted read-only. The superblock is marked "not clean" while the volume is mounted for
 * writing and "clean" again by unmount and power-off, so a crash is recognised at the next mount.
 *
 * There is no journal. ext2_sync_fs() writes file data first, waits for the disk to commit it, then the metadata in
 * the order in which it was changed, and commits again: after a power cut the file system can hold the damage ext2
 * allows (leaked blocks and inodes, wrong link counts and free counts, an entry for an inode that is gone, a file
 * whose indirect block lists more blocks than its size covers) and fsck repairs it, but a block is never given to two
 * owners by an ordering mistake of the driver, and a block pointer never reaches the disk before the data of its
 * block: a file that was being written can come back shorter, with holes, or (fsck moves the size to the end of the
 * last block the map lists) with zeros up to the end of its last block, never with another file's old data.
 * The flush thread, sync and fsync are this one path.
 */
#define LOG_MODULE "ext2"
#include <kernel/core/log.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/fs/vfs/fs_init.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/process/process.h>
#include <kernel/lib/string.h>
#include "ext2_priv.h"

#define EXT2_SUPER_MAGIC 0xEF53
#define SYNC_AHEAD 256u         /* with more dirty pages than these a sync writes data before it holds the writers back */

static vfs_driver_t ext2_driver;

struct ext2_super *ext2_sb_get(struct ext2_sb_info *sbi, struct ebuf **hold) {
    struct ebuf *b = eb_get(sbi, sbi->sb_blk);

    *hold = b;
    return b ? (struct ext2_super *)(b->data + sbi->sb_off) : NULL;
}

/* ---- probing and mounting -------------------------------------------------------------------------------------------- */

static int read_super(disk_t *disk, struct ext2_super *es) {
    uint32_t ss = disk->blk_dev.sector_size;
    uint8_t *tmp;
    int rc;

    if (ss > 1024) return -EINVAL;
    tmp = kmalloc(1024);
    if (!tmp) return -ENOMEM;
    rc = disk_read_raw_sectors(disk, 1024 / ss, tmp, 1024 / ss) ? -EIO : 0;
    if (rc == 0) memcpy(es, tmp, sizeof(*es));
    kfree(tmp);
    return rc;
}

bool ext2_probe(disk_t *disk) {
    struct ext2_super es;

    return read_super(disk, &es) == 0 && es.magic == EXT2_SUPER_MAGIC;
}

/* Largest file size: the block map and the 32-bit count of 512-byte sectors both bound it. */
static uint64_t max_file_bytes(const struct ext2_sb_info *sbi) {
    uint64_t apb = sbi->apb, blocks = EXT2_NDIR_BLOCKS + apb + apb * apb + apb * apb * apb;
    uint64_t sector_limit = ((1ull << 32) - 1) / (sbi->bs / 512);
    uint64_t bytes = MIN(blocks, sector_limit) * sbi->bs;

    if (!(sbi->ro_compat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE)) bytes = MIN(bytes, 0x7fffffffull);
    return bytes;
}

static bool in_volume(const struct ext2_sb_info *sbi, uint32_t blk, uint32_t n) {
    return blk >= sbi->first_data_block && (uint64_t)blk + n <= sbi->blocks_count;
}

/* Reads the superblock into sbi, checking what the driver relies on. */
static int parse_super(struct ext2_sb_info *sbi, const struct ext2_super *es, const char *dev) {
    uint64_t disk_bytes = sbi->disk->blk_dev.total_sectors * sbi->disk->blk_dev.sector_size;
    uint32_t unknown_incompat = es->rev_level ? es->feature_incompat & ~EXT2_INCOMPAT_SUPPORTED : 0;
    int rc;

    if (es->magic != EXT2_SUPER_MAGIC) return -EINVAL;
    if (es->rev_level > 1) { LOG_ERROR("%s: unsupported revision %u", dev, es->rev_level); return -EINVAL; }
    if (es->log_block_size > 2) { LOG_ERROR("%s: unsupported block size", dev); return -EINVAL; }
    sbi->bs = 1024u << es->log_block_size;
    sbi->bs_bits = 10 + es->log_block_size;
    sbi->apb = sbi->bs / 4;
    rc = eb_cache_start(sbi);
    if (rc) return rc;
    if (sbi->bs < sbi->disk->blk_dev.sector_size) { LOG_ERROR("%s: block size below the sector size", dev); return -EINVAL; }
    if (unknown_incompat) { LOG_ERROR("%s: unsupported incompatible features %#x", dev, unknown_incompat); return -EINVAL; }
    sbi->compat = es->rev_level ? es->feature_compat : 0;
    sbi->incompat = es->rev_level ? es->feature_incompat : 0;
    sbi->ro_compat = es->rev_level ? es->feature_ro_compat : 0;
    sbi->blocks_count = es->blocks_count;
    sbi->r_blocks = es->r_blocks_count;
    sbi->first_data_block = es->first_data_block;
    sbi->blocks_per_group = es->blocks_per_group;
    sbi->inodes_per_group = es->inodes_per_group;
    sbi->inodes_count = es->inodes_count;
    sbi->inode_size = es->rev_level ? es->inode_size : EXT2_GOOD_OLD_INODE_SIZE;
    sbi->first_ino = es->rev_level ? es->first_ino : EXT2_GOOD_OLD_FIRST_INO;
    if (sbi->first_data_block != (sbi->bs == 1024 ? 1u : 0u) || sbi->blocks_count <= sbi->first_data_block ||
        (uint64_t)sbi->blocks_count * sbi->bs > disk_bytes) { LOG_ERROR("%s: bad block counts", dev); return -EINVAL; }
    if (sbi->blocks_per_group == 0 || sbi->blocks_per_group > 8 * sbi->bs || sbi->inodes_per_group == 0 ||
        sbi->inodes_per_group > 8 * sbi->bs) { LOG_ERROR("%s: bad group geometry", dev); return -EINVAL; }
    if (sbi->inode_size < EXT2_GOOD_OLD_INODE_SIZE || sbi->inode_size > sbi->bs || (sbi->inode_size & (sbi->inode_size - 1))) {
        LOG_ERROR("%s: bad inode size %u", dev, sbi->inode_size);
        return -EINVAL;
    }
    sbi->ngroups = (sbi->blocks_count - sbi->first_data_block + sbi->blocks_per_group - 1) / sbi->blocks_per_group;
    if ((uint64_t)sbi->ngroups * sbi->inodes_per_group != sbi->inodes_count || sbi->first_ino < EXT2_GOOD_OLD_FIRST_INO ||
        sbi->first_ino > sbi->inodes_per_group) { LOG_ERROR("%s: bad inode counts", dev); return -EINVAL; }
    sbi->gdt_blocks = (sbi->ngroups * (uint32_t)sizeof(struct ext2_gd) + sbi->bs - 1) / sbi->bs;
    sbi->sb_blk = sbi->first_data_block;
    sbi->sb_off = sbi->bs == 1024 ? 0 : 1024;
    sbi->rdonly = (sbi->ro_compat & ~EXT2_RO_COMPAT_SUPPORTED) != 0;
    return 0;
}

static int load_groups(struct ext2_sb_info *sbi, const char *dev) {
    uint32_t per = sbi->bs / sizeof(struct ext2_gd);
    uint32_t itable_blocks = (sbi->inodes_per_group * sbi->inode_size + sbi->bs - 1) / sbi->bs;

    sbi->grp = kmalloc(sizeof(*sbi->grp) * sbi->ngroups);
    if (!sbi->grp) return -ENOMEM;
    memset(sbi->grp, 0, sizeof(*sbi->grp) * sbi->ngroups);
    for (uint32_t g = 0; g < sbi->ngroups; g++) {
        struct ebuf *b = eb_get(sbi, sbi->first_data_block + 1 + g / per);
        const struct ext2_gd *gd;
        struct ext2_group *grp = &sbi->grp[g];

        if (!b) return -EIO;
        gd = (const struct ext2_gd *)b->data + g % per;
        grp->block_bitmap = gd->block_bitmap;
        grp->inode_bitmap = gd->inode_bitmap;
        grp->inode_table = gd->inode_table;
        grp->free_blocks = gd->free_blocks_count;
        grp->free_inodes = gd->free_inodes_count;
        grp->used_dirs = gd->used_dirs_count;
        eb_put(sbi, b);
        grp->first_block = sbi->first_data_block + g * sbi->blocks_per_group;
        grp->nblocks = g == sbi->ngroups - 1 ? sbi->blocks_count - grp->first_block : sbi->blocks_per_group;
        if (!in_volume(sbi, grp->block_bitmap, 1) || !in_volume(sbi, grp->inode_bitmap, 1) ||
            !in_volume(sbi, grp->inode_table, itable_blocks) || grp->free_blocks > grp->nblocks ||
            grp->free_inodes > sbi->inodes_per_group) {
            LOG_ERROR("%s: group %u descriptor is damaged", dev, g);
            return -EINVAL;
        }
    }
    return 0;
}

static void write_state(struct ext2_sb_info *sbi, bool clean) {
    struct ebuf *hold;
    struct ext2_super *es = ext2_sb_get(sbi, &hold);

    if (!es) return;
    es->state = (uint16_t)(clean ? es->state | EXT2_VALID_FS : es->state & ~EXT2_VALID_FS);
    es->wtime = vfs_time();
    es->free_blocks_count = (uint32_t)ext2_free_blocks_total(sbi);
    es->free_inodes_count = (uint32_t)ext2_free_inodes_total(sbi);
    eb_dirty(sbi, hold);
    eb_put(sbi, hold);
}

/* Whether the comma-separated option list holds `name`. */
static bool opt_has(const char *opts, const char *name) {
    size_t n = strlen(name);

    for (const char *p = opts; p && *p; ) {
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);

        if (len == n && !memcmp(p, name, n)) return true;
        p += len + (end ? 1 : 0);
    }
    return false;
}

static struct inode *ext2_mount(struct super_block *sb, const char *device, const char *opts) {
    struct ext2_sb_info *sbi;
    struct ext2_super es;
    struct ebuf *hold;
    struct ext2_super *live;
    struct inode *root = NULL;
    disk_t *disk = device ? fs_disk(device) : NULL;
    const char *dev = device ? device : "?";
    bool want_ro = opt_has(opts, "ro");

    if (!disk || read_super(disk, &es)) { LOG_ERROR("cannot read the superblock of %s", dev); return NULL; }
    sbi = kmalloc(sizeof(*sbi));
    if (!sbi) return NULL;
    memset(sbi, 0, sizeof(*sbi));
    sbi->sb = sb;
    sbi->disk = disk;
    spinlock_init(&sbi->bc_lock);
    spinlock_init(&sbi->ihash_lock);
    spinlock_init(&sbi->wb_lock);
    sb->ctx = sbi;
    if (parse_super(sbi, &es, dev) || load_groups(sbi, dev)) goto fail;
    sbi->was_unclean = !(es.state & EXT2_VALID_FS) || (es.state & EXT2_ERROR_FS);
    if (sbi->rdonly) LOG_WARN("%s: unknown read-only compatible features: mounted read-only", dev);
    sbi->rdonly |= want_ro;
    sb->maxbytes = max_file_bytes(sbi);
    if (sbi->rdonly) sb->flags |= SB_RDONLY;
    if (sbi->compat & EXT2_FEATURE_COMPAT_EXT_ATTR) sb->flags |= SB_XATTR;

    if (ext2_iget(sbi, EXT2_ROOT_INO, &root) || !S_ISDIR(root->mode)) { LOG_ERROR("%s: no root directory", dev); goto fail; }
    sbi->root = root;
    if (sbi->was_unclean) LOG_WARN("%s: not cleanly unmounted", dev);
    if (!sbi->rdonly) {
        live = ext2_sb_get(sbi, &hold);
        if (!live) goto fail_root;
        live->mnt_count++;
        live->mtime = vfs_time();
        eb_dirty(sbi, hold);
        eb_put(sbi, hold);
        write_state(sbi, false);                            /* on disk before anything else changes */
        if (eb_flush(sbi) || disk_flush(disk)) { LOG_ERROR("%s: cannot write the superblock", dev); goto fail_root; }
        ext2_orphan_cleanup(sbi);
    }
    LOG_INFO("%s: ext2, %u MiB, %u byte blocks, %u groups%s", dev, (unsigned)((uint64_t)sbi->blocks_count * sbi->bs >> 20),
             sbi->bs, sbi->ngroups, sbi->rdonly ? ", read-only" : "");
    return root;

fail_root:
    sbi->dead = true;                                       /* the root's eviction frees the volume */
    iput(root);
    sb->ctx = NULL;
    return NULL;
fail:
    if (root) iput(root);
    eb_free_all(sbi);
    ext2_alloc_free_maps(sbi);
    kfree(sbi->grp);
    kfree(sbi);
    sb->ctx = NULL;
    return NULL;
}

/* ---- flushing --------------------------------------------------------------------------------------------------------- */

static bool has_dirty(struct ext2_sb_info *sbi) {
    pc_page_t *p = pc_first_dirty(sbi);

    if (p) { pc_put(p); return true; }
    return sbi->bc_dirty_head != NULL || sbi->bc_first_head != NULL;
}

int ext2_sync_fs(struct ext2_sb_info *sbi) {
    int rc, erc;
    bool dirty;

    if (sbi->rdonly || sbi->shut || sbi->dead) return 0;
    ext2_debug_start(sbi);
    mutex_lock(&sbi->sync_lock);
    sbi->sync_owner = get_current_process()->pid;
    dirty = has_dirty(sbi);
    if (!dirty) { mutex_unlock(&sbi->sync_lock); return 0; }
    rc = 0;
    if (pc_dirty_count() > SYNC_AHEAD) rc = ext2_writeback_some(sbi, pc_dirty_count());    /* most of it while others may write */
    ext2_alloc_commit_begin(sbi);
    eb_writers_stop(sbi);                                   /* no write is half done while its data and its inode are written */
    erc = ext2_writeback(sbi, NULL);                        /* file data before the metadata that points at it */
    if (erc == -ENOMEM) {                                   /* some of it is not written: nor is what points at it, until the next sync */
        eb_writers_go(sbi);
        mutex_unlock(&sbi->sync_lock);
        return erc;
    }
    if (!rc) rc = erc;
    write_state(sbi, false);                                /* counters and time */
    erc = eb_flush_begin(sbi);
    if (disk_flush(sbi->disk) && !erc) erc = -EIO;
    erc = eb_flush_end(sbi, erc, false);
    if (disk_flush(sbi->disk) && !erc) erc = -EIO;
    eb_writers_go(sbi);
    if (!rc && !erc) ext2_alloc_commit_end(sbi);
    mutex_unlock(&sbi->sync_lock);
    return rc ? rc : erc;
}

/* Puts the renames in flight on the disk, after the data of the files they move. */
int ext2_settle(struct ext2_sb_info *sbi) {
    int rc;

    if (sbi->rdonly || sbi->shut || sbi->dead) return 0;
    mutex_lock(&sbi->sync_lock);
    sbi->sync_owner = get_current_process()->pid;
    eb_writers_stop(sbi);
    rc = ext2_writeback(sbi, NULL);
    if (!rc) {
        rc = eb_flush_begin(sbi);
        if (disk_flush(sbi->disk) && !rc) rc = -EIO;
        rc = eb_flush_end(sbi, rc, true);
        if (disk_flush(sbi->disk) && !rc) rc = -EIO;        /* the last round must be on the disk before the caller goes on */
    }
    eb_writers_go(sbi);
    mutex_unlock(&sbi->sync_lock);
    return rc;
}

static int ext2_sync(void *ctx) { return ext2_sync_fs(ctx); }

/* Power-off: everything to disk and the volume marked clean. Nothing may change afterwards. */
static void ext2_shutdown(void *ctx) {
    struct ext2_sb_info *sbi = ctx;

    if (sbi->rdonly || sbi->shut || sbi->dead) return;
    ext2_sync_fs(sbi);
    mutex_lock(&sbi->sync_lock);
    write_state(sbi, true);
    eb_flush(sbi);
    disk_flush(sbi->disk);
    sbi->shut = true;
    mutex_unlock(&sbi->sync_lock);
}

static int ext2_unmount(void *ctx) {
    struct ext2_sb_info *sbi = ctx;

    if (sbi->ninodes != 1 || sbi->root->refs != 1) return -EBUSY;
    ext2_shutdown(sbi);
    sbi->dead = true;
    pc_drop_owner(sbi);
    return 0;
}

/* Whether group g keeps a copy of the superblock and the group descriptors. */
static bool group_has_backup(const struct ext2_sb_info *sbi, uint32_t g) {
    if (!(sbi->ro_compat & EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER) || g <= 1) return true;
    for (uint32_t base = 3; base <= 7; base += 2) {
        uint64_t p = base;

        while (p < g) p *= base;
        if (p == g) return true;
    }
    return false;
}

static int ext2_statfs(void *ctx, struct kstatfs *st) {
    struct ext2_sb_info *sbi = ctx;
    uint64_t itable = (uint64_t)(sbi->inodes_per_group * sbi->inode_size + sbi->bs - 1) / sbi->bs;
    uint64_t overhead = sbi->first_data_block, freeb = ext2_free_blocks_total(sbi);
    struct ebuf *hold;
    struct ext2_super *es = ext2_sb_get(sbi, &hold);
    uint64_t reserved_gdt = es ? es->reserved_gdt_blocks : 0;

    eb_put(sbi, hold);
    for (uint32_t g = 0; g < sbi->ngroups; g++)
        overhead += 2 + itable + (group_has_backup(sbi, g) ? 1 + sbi->gdt_blocks + reserved_gdt : 0);
    st->f_bsize = st->f_frsize = sbi->bs;
    st->f_blocks = sbi->blocks_count - overhead;
    st->f_bfree = freeb;
    st->f_bavail = freeb > sbi->r_blocks ? freeb - sbi->r_blocks : 0;
    st->f_files = sbi->inodes_count;
    st->f_ffree = ext2_free_inodes_total(sbi);
    st->f_namelen = EXT2_NAME_LEN;
    return 0;
}

static vfs_driver_t ext2_driver = {
    .fs_name = "ext2",
    .magic = EXT2_SUPER_MAGIC,
    .mount_native = ext2_mount,
    .unmount = ext2_unmount,
    .statfs = ext2_statfs,
    .sync = ext2_sync,
    .shutdown = ext2_shutdown,
    .read = ext2_read,
    .read_fast = ext2_read_fast,
    .write = ext2_write,
    .truncate = ext2_truncate,
    .fsync = ext2_fsync,
    .readdir = ext2_readdir,
};

int ext2_init(void) { return vfs_register_driver(&ext2_driver); }
