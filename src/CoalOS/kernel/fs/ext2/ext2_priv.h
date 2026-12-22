/**
 * @file ext2_priv.h
 * @brief On-disk layout and in-memory structures shared by the ext2 driver files.
 *
 * Locking, outermost first: the VFS locks (rename lock, directory inode locks), the inode lock of the file whose
 * data or block map changes, a group lock (bitmap and counters of one block group; never two at once), the
 * superblock lock, then the short spinlocks (inode hash, block cache, per-inode field lock). Nothing sleeps under a
 * spinlock, and no code relies on interrupts being off for exclusion.
 */
#ifndef EXT2_PRIV_H
#define EXT2_PRIV_H

#include <kernel/memory/reclaim.h>
#include <kernel/fs/ext2.h>
#include <kernel/fs/vfs/fs_init.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/fs/vfs/page_cache.h>
#include <kernel/drivers/storage/disk.h>
#include <kernel/drivers/wait.h>
#include <kernel/sync/mutex.h>
#include <kernel/sync/spinlock.h>

#define EXT2_MAGIC          0xEF53
#define EXT2_ROOT_INO       2
#define EXT2_GOOD_OLD_FIRST_INO 11
#define EXT2_GOOD_OLD_INODE_SIZE 128
#define EXT2_NDIR_BLOCKS    12
#define EXT2_IND_BLOCK      12
#define EXT2_DIND_BLOCK     13
#define EXT2_TIND_BLOCK     14
#define EXT2_N_BLOCKS       15
#define EXT2_LINK_MAX       65000u
#define EXT2_FAST_SYMLINK   60u             /* longest target kept in i_block */

#define EXT2_VALID_FS       1u              /* s_state: cleanly unmounted */
#define EXT2_ERROR_FS       2u
#define EXT2_ERRORS_CONTINUE 1u
#define EXT2_ERRORS_RO      2u

#define EXT2_FEATURE_COMPAT_DIR_PREALLOC 0x0001u
#define EXT2_FEATURE_COMPAT_EXT_ATTR     0x0008u
#define EXT2_FEATURE_COMPAT_DIR_INDEX    0x0020u
#define EXT2_FEATURE_INCOMPAT_FILETYPE   0x0002u
#define EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER 0x0001u
#define EXT2_FEATURE_RO_COMPAT_LARGE_FILE   0x0002u
#define EXT2_INCOMPAT_SUPPORTED          EXT2_FEATURE_INCOMPAT_FILETYPE
#define EXT2_RO_COMPAT_SUPPORTED         (EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER | EXT2_FEATURE_RO_COMPAT_LARGE_FILE)

#define EXT2_INDEX_FL       0x00001000u     /* hashed directory: cleared when we change it */

#define EXT2_MIN_BLOCK_SIZE 1024u
#define EXT2_MAX_BLOCK_SIZE 4096u
#define EXT2_NAME_LEN       255
#define EXT2_FT_UNKNOWN 0
#define EXT2_FT_REG     1
#define EXT2_FT_DIR     2
#define EXT2_FT_CHR     3
#define EXT2_FT_BLK     4
#define EXT2_FT_FIFO    5
#define EXT2_FT_SOCK    6
#define EXT2_FT_SYMLINK 7

/* Superblock, as far as the driver reads or writes it. The rest of the 1024 bytes is left alone. */
struct ext2_super {
    uint32_t inodes_count, blocks_count, r_blocks_count, free_blocks_count, free_inodes_count;
    uint32_t first_data_block, log_block_size, log_frag_size;
    uint32_t blocks_per_group, frags_per_group, inodes_per_group;
    uint32_t mtime, wtime;
    uint16_t mnt_count, max_mnt_count, magic, state, errors, minor_rev_level;
    uint32_t lastcheck, checkinterval, creator_os, rev_level;
    uint16_t def_resuid, def_resgid;
    uint32_t first_ino;
    uint16_t inode_size, block_group_nr;
    uint32_t feature_compat, feature_incompat, feature_ro_compat;
    uint8_t  uuid[16];
    char     volume_name[16];
    char     last_mounted[64];
    uint32_t algo_bitmap;
    uint8_t  prealloc_blocks, prealloc_dir_blocks;
    uint16_t reserved_gdt_blocks;
    uint8_t  journal_uuid[16];
    uint32_t journal_inum, journal_dev, last_orphan;
    uint8_t  rest[1024 - 236];
} __attribute__((packed));

struct ext2_gd {
    uint32_t block_bitmap, inode_bitmap, inode_table;
    uint16_t free_blocks_count, free_inodes_count, used_dirs_count, flags;
    uint32_t reserved[3];
} __attribute__((packed));

struct ext2_raw_inode {
    uint16_t mode, uid;
    uint32_t size, atime, ctime, mtime, dtime;
    uint16_t gid, links_count;
    uint32_t blocks, flags, osd1;
    uint32_t block[EXT2_N_BLOCKS];
    uint32_t generation, file_acl, size_high, faddr;
    uint8_t  frag, fsize;
    uint16_t pad1, uid_high, gid_high;
    uint32_t reserved2;
} __attribute__((packed));

struct ext2_dirent {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len, file_type;
    char     name[];
} __attribute__((packed));

#define EXT2_DIR_HDR      8u
#define EXT2_DIR_REC_LEN(n) ((EXT2_DIR_HDR + (n) + 3u) & ~3u)

/* ---- in-memory structures ------------------------------------------------------------------------------- */

/** A cached file system block (metadata, directories, symlink targets). */
struct ebuf {
    uint32_t blk;
    uint32_t refs;
    uint32_t flags;
    uint64_t used;                      /* stamp of when it was let go last (reclaim.h) */
    uint8_t *data;
    struct ebuf *hnext;
    struct ebuf *lprev, *lnext;         /* LRU of the buffers that can be dropped, most recent first */
    bool on_lru;
    struct ebuf *dprev, *dnext;         /* dirty list, oldest first */
    uint32_t *dep;                      /* blocks that must reach the disk before this one (see eb_order) */
    uint16_t ndep, dep_cap, dep_claimed;   /* dependencies that the running flush has seen */
    uint32_t slot;                      /* its place in the set of the running flush */
    uint8_t  first;                     /* EB_FIRST_*: nothing valid is on the disk in this block yet (see eb_first) */
    struct ebuf *fprev, *fnext;         /* the list of those, oldest first */
    uint8_t *image;                     /* what is being written instead of data (eb_hold) */
};

/* What a newly allocated metadata block holds on the disk before anything points at it (eb_first). */
#define EB_FIRST_ZERO 1u                /* zeros: an indirect block without pointers */
#define EB_FIRST_DIR  2u                /* a directory block without entries */
#define EB_FIRST_DOTS 3u                /* the first block of a directory: "." and ".." */

/* Blocks or inodes that are free but not to be handed out yet: those in the map and those in [lo, hi). */
struct ext2_pend {
    uint8_t *map;
    uint32_t lo, hi;
};

struct ext2_group {
    mutex_t  lock;                      /* bitmaps and counters of this group */
    uint32_t block_bitmap, inode_bitmap, inode_table;
    uint32_t free_blocks, free_inodes, used_dirs;
    uint32_t first_block, nblocks;
    struct ext2_pend pend_b[2], pend_i[2];      /* freed since the last completed flush [0], or before the running one [1] */
    uint32_t low_b, low_i;              /* no bit that could be handed out is clear below this in the block / inode bitmap */
};

#define EXT2_HASH_BITS 8
#define EXT2_BC_HASH_BITS 12

struct ext2_sb_info {
    struct super_block *sb;
    disk_t     *disk;
    struct inode *root;
    uint32_t    bs, bs_bits, apb;               /* block size, its log2, block numbers per indirect block */
    uint32_t    blocks_count, r_blocks, first_data_block;
    uint32_t    inodes_count, inodes_per_group, blocks_per_group, inode_size, first_ino, ngroups, gdt_blocks;
    uint32_t    compat, incompat, ro_compat;
    uint32_t    sb_blk, sb_off;                 /* where the superblock sits */
    bool        rdonly;
    bool        shut;                           /* power-off: marked clean, no more changes */
    bool        dead;                           /* unmounted: only the root inode is left to go */
    bool        was_unclean;
    struct ext2_group *grp;

    mutex_t     sb_lock;                        /* superblock fields (orphan list, state) */
    uint32_t    sync_owner;                     /* pid inside sync_lock, for ext2_debug.c */
    mutex_t     sync_lock;                      /* one flush at a time */

    spinlock_t  bc_lock;                        /* block cache */
    struct ebuf *bc_hash[1u << EXT2_BC_HASH_BITS];
    struct ebuf *bc_lru_head, *bc_lru_tail, *bc_dirty_head, *bc_dirty_tail;
    uint32_t    bc_count, bc_keep;              /* buffers in the cache, and how many reclaim leaves to the end (eb_cache_start) */
    struct reclaimer bc_reclaim;
    struct ebuf *bc_first_head, *bc_first_tail; /* new blocks whose first version is not on the disk yet (eb_first) */
    struct ebuf_hold *bc_holds;                 /* parts of blocks that the disk must see change late (eb_hold) */
    uint32_t    bc_nomem;                       /* times there was no memory for a buffer */
    uint32_t    bc_seq;                         /* flushes begun: an inode made since the last one is not on the disk */
    uint8_t    *bc_image;                       /* a block of zeros and room for first sectors (write_first) */
    uint32_t    bc_strong;                      /* orderings of the highest value recorded since they were last written out */
    bool        bc_flushing;                    /* one flush at a time */
    uint32_t    wr_active;                      /* data writes between eb_writers_enter and eb_writers_leave */
    bool        wr_hold;                        /* a sync waits for them and keeps new ones out */
    drv_waitq_t bc_wq;

    spinlock_t  wb_lock;                        /* which files write-back holds: wb_pick and every inode's wb_held */
    uint32_t    wb_pick;                        /* the inode number write-back is taking a reference on right now, 0: none */
    drv_waitq_t wb_wq;                          /* a deleter waits here for write-back to let go of its file */

    spinlock_t  ihash_lock;                     /* in-memory inodes by number */
    struct inode *ihash[1u << EXT2_HASH_BITS];
    uint32_t    ninodes;
    uint32_t    dirty_inodes;                   /* files with dirty data pages (diagnostics) */
};

struct ext2_inode_info {
    uint32_t blk[EXT2_N_BLOCKS];
    uint32_t flags, dtime, generation, file_acl;
    uint32_t i_blocks;                          /* 512-byte units, as on disk */
    uint32_t goal;                              /* last block allocated for this file */
    uint32_t ra_next, ra_win;                   /* read-ahead state */
    uint32_t dirty_lo, dirty_hi;                /* range of pages that may be dirty: [lo, hi) */
    uint32_t page_hi;                           /* one past the highest page index ever cached */
    uint32_t born;                              /* bc_seq when the inode was made; 0: read from the disk */
    bool orphan;                                /* on the on-disk orphan list (i_dtime links to the next entry) */
    uint32_t wb_held;                           /* references write-back of the volume holds until its command is written (sbi->wb_lock) */
    struct ext2_sb_info *sbi;
    spinlock_t flock;                           /* mode, owner, link count and times */
    struct inode *hnext;                        /* inode hash chain */
};

static inline struct ext2_inode_info *EI(const struct inode *i) { return i->priv; }

/* ---- ext2_buf.c: block cache ---------------------------------------------------------------------------- */
struct ebuf *eb_get(struct ext2_sb_info *sbi, uint32_t blk);        /* read it; NULL on I/O error */
struct ebuf *eb_new(struct ext2_sb_info *sbi, uint32_t blk);        /* a zeroed block, dirty; no read */
struct ebuf *eb_get_ahead(struct ext2_sb_info *sbi, uint32_t blk, uint32_t end);   /* eb_get that also reads what follows, below end */
void eb_put(struct ext2_sb_info *sbi, struct ebuf *b);
void eb_dirty(struct ext2_sb_info *sbi, struct ebuf *b);
void eb_forget(struct ext2_sb_info *sbi, uint32_t blk, uint32_t n); /* the blocks are free: drop them, dirty or not */
void eb_order(struct ext2_sb_info *sbi, uint32_t later, uint32_t earlier);   /* write block `earlier` before block `later` */
void eb_order_weak(struct ext2_sb_info *sbi, uint32_t later, uint32_t earlier);   /* the first to be given up when orderings form a cycle */
void eb_order_strong(struct ext2_sb_info *sbi, uint32_t later, uint32_t earlier); /* the last: breaking it can lose a file */
int  eb_write_now(struct ext2_sb_info *sbi, struct ebuf *b);        /* write b now and mark it clean: a new block ahead of what points to it */
int  eb_first(struct ext2_sb_info *sbi, struct ebuf *b, uint8_t kind);     /* a new block that something will point at: its empty form reaches the disk first */
void eb_order_keep(struct ext2_sb_info *sbi, uint32_t later, uint32_t earlier);   /* worth as much; only an entry after an inode, so no two of them form a cycle */
int  eb_order_room(struct ext2_sb_info *sbi, uint32_t later, uint16_t n);  /* memory for n orderings of `later`: with it they cannot be lost */
struct ebuf_hold;
int  eb_hold(struct ext2_sb_info *sbi, uint32_t blk, uint32_t off, uint32_t len, uint32_t until, struct ebuf_hold **out);   /* these bytes change on the disk after block `until` */
void eb_hold_cancel(struct ext2_sb_info *sbi, struct ebuf_hold *h);
void eb_unhold(struct ext2_sb_info *sbi, uint32_t blk, uint32_t off);
void ext2_debug_start(struct ext2_sb_info *sbi);                   /* coal.ext2wd=SECONDS: log the lock state periodically */
void eb_writers_enter(struct ext2_sb_info *sbi);                    /* a data write is a unit: a sync never sees half of one */
void eb_writers_leave(struct ext2_sb_info *sbi);
void eb_writers_stop(struct ext2_sb_info *sbi);                     /* waits for the writes in flight and holds new ones back */
void eb_writers_go(struct ext2_sb_info *sbi);
int  eb_flush_begin(struct ext2_sb_info *sbi);                      /* the half of a flush that may share a disk flush with file data; */
int  eb_flush_end(struct ext2_sb_info *sbi, int begun, bool strong);   /* ... and the rest (strong: only the blocks tied by eb_order_strong) */
int  eb_flush(struct ext2_sb_info *sbi);                            /* write every dirty block, dependencies first, else oldest change first */
void eb_free_all(struct ext2_sb_info *sbi);
int  eb_cache_start(struct ext2_sb_info *sbi);                      /* mount: from now on the cache gives memory back when asked */
/** Reads or writes disk blocks [blk, blk+n) to or from segments of memory; the caller guarantees contiguity. */
int  ext2_dev_rw(struct ext2_sb_info *sbi, uint32_t blk, const blk_seg_t *segs, unsigned nseg, bool write);
/* ext2_dev_rw without the wait: the command joins batch b (disk_batch_wait waits for it). */
int  ext2_dev_start(struct ext2_sb_info *sbi, blk_batch_t *b, uint32_t blk, const blk_seg_t *segs, unsigned nseg, bool write);

/* ---- ext2_alloc.c ---------------------------------------------------------------------------------------- */
int  ext2_alloc_block(struct ext2_sb_info *sbi, uint32_t goal, uint32_t *out);
void ext2_free_blocks(struct ext2_sb_info *sbi, uint32_t start, uint32_t n);
int  ext2_alloc_ino(struct ext2_sb_info *sbi, const struct inode *dir, bool is_dir, uint32_t *out);
void ext2_free_ino(struct ext2_sb_info *sbi, uint32_t ino, bool was_dir);
uint32_t ext2_itable_blk(const struct ext2_sb_info *sbi, uint32_t ino);     /* block of the inode table that holds ino */
uint32_t ext2_bbitmap_blk(const struct ext2_sb_info *sbi, uint32_t blk);    /* block bitmap block that covers blk */
void ext2_alloc_commit_begin(struct ext2_sb_info *sbi);     /* a flush starts: what was freed so far is covered by it */
void ext2_alloc_commit_end(struct ext2_sb_info *sbi);       /* the flush is on the disk: those blocks and inodes may be reused */
void ext2_alloc_free_maps(struct ext2_sb_info *sbi);
uint64_t ext2_free_blocks_total(const struct ext2_sb_info *sbi);
uint64_t ext2_free_inodes_total(const struct ext2_sb_info *sbi);

/* ---- ext2_inode.c ---------------------------------------------------------------------------------------- */
int  ext2_iget(struct ext2_sb_info *sbi, uint32_t ino, struct inode **out);
struct inode *ext2_new_inode(struct inode *dir, uint32_t mode, uint32_t rdev, int *err);
int  ext2_write_inode(struct inode *i);
int  ext2_xattr_load(struct inode *i);                              /* the attribute block into the in-memory list */
int  ext2_xattr_commit(struct inode *i);                            /* the list into the attribute block */
void ext2_evict(struct inode *i);
void ext2_put_deleted(struct inode *i);                             /* inode_ops.put_deleted, ext2_file.c */
int  ext2_hold_inode(struct inode *i, uint32_t until, struct ebuf_hold **out);   /* what happens to it next reaches the disk after block `until` */
int  ext2_bmap(struct inode *i, uint32_t lblk, bool create, uint32_t *out);
int  ext2_truncate_blocks(struct inode *i, uint32_t first_free);    /* free every block from logical block first_free on */
void ext2_touch(struct inode *i, bool mtime);
void ext2_nlink_add(struct inode *i, int delta);
void ext2_nlink_set(struct inode *i, uint32_t n);
int  ext2_orphan_add(struct inode *i);
int  ext2_orphan_cleanup(struct ext2_sb_info *sbi);

/* ---- ext2_dir.c ------------------------------------------------------------------------------------------ */
int  ext2_dir_lookup(struct inode *dir, const char *name, size_t len, uint32_t *ino);
int  ext2_dir_add(struct inode *dir, const char *name, size_t len, uint32_t ino, uint32_t mode);
int  ext2_dir_remove(struct inode *dir, const char *name, size_t len, bool moved);     /* moved: the inode lives on under another name */
int  ext2_dir_retarget(struct inode *dir, const char *name, size_t len, uint32_t ino, uint32_t mode);
int  ext2_dir_blk(struct inode *dir, const char *name, size_t len, uint32_t *blk);   /* block that holds the entry */
int  ext2_dir_empty(struct inode *dir);                                 /* 0, -ENOTEMPTY or an error */
int  ext2_dir_init(struct inode *dir, uint32_t parent_ino);             /* "." and ".." in a new directory */
int  ext2_dir_set_parent(struct inode *dir, uint32_t parent_ino);
int  ext2_readdir(vnode_t *v, off_t *pos, struct vfs_dirent *out);
uint8_t ext2_ft_of(uint32_t mode);

/* ---- ext2_file.c ----------------------------------------------------------------------------------------- */
ssize_t ext2_read(vnode_t *v, off_t pos, void *buf, size_t len);
long ext2_read_fast(vnode_t *v, off_t pos, void *ubuf, size_t len);
ssize_t ext2_write(vnode_t *v, off_t pos, const void *buf, size_t len);
int  ext2_truncate(vnode_t *v, off_t len);
int  ext2_fsync(vnode_t *v);
void ext2_pages_adopt(struct inode *i);                                 /* a reloaded inode takes over the pages its file left cached */
int  ext2_writeback(struct ext2_sb_info *sbi, struct inode *only);     /* dirty file pages to disk, in order */
int  ext2_writeback_some(struct ext2_sb_info *sbi, size_t pages);       /* about that many, whoever goes on writing */
int  ext2_set_size(struct inode *i, uint64_t len);                      /* truncate with the inode lock held */
void ext2_drop_pages(struct inode *i);
int  ext2_symlink_read(struct inode *i, char *buf, size_t size);

/* ---- ext2.c ---------------------------------------------------------------------------------------------- */
int  ext2_sync_fs(struct ext2_sb_info *sbi);
int  ext2_settle(struct ext2_sb_info *sbi);                         /* file data, then the blocks that renames tie together */
struct ext2_super *ext2_sb_get(struct ext2_sb_info *sbi, struct ebuf **hold);
extern const struct inode_ops ext2_iops;

#define EXT2_DBG_ASSERT(x) ((void)0)

#endif
