/**
 * @file ext2_buf.c
 * @brief Block cache of the ext2 driver: superblock, group descriptors, bitmaps, inode tables, indirect blocks,
 *        directories and symbolic link targets. File data lives in the page cache instead.
 *
 * Buffers are indexed by block number. A change marks the buffer dirty; ext2_sync_fs() writes the dirty buffers
 * oldest change first, so the order in which the code dirtied metadata (inode and bitmaps before the directory
 * entry that names a new file; the entry first when a name goes away) is the order in which it reaches the disk.
 * The cache lock is never held across I/O: a buffer being read or written is marked and other users wait for it.
 */
#define LOG_MODULE "ext2"
#include <kernel/core/log.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/lib/string.h>
#include "ext2_priv.h"

#define BF_LOADING 1u
#define BF_DIRTY   2u
#define BF_WRITING 4u
#define BF_ERROR   8u
#define BC_MAX     2048u        /* soft limit; dirty or referenced buffers are never dropped */

int ext2_dev_rw(struct ext2_sb_info *sbi, uint32_t blk, const blk_seg_t *segs, unsigned nseg, bool write) {
    uint64_t lba = (uint64_t)blk * sbi->bs / sbi->disk->blk_dev.sector_size;

    return disk_rw_sg(sbi->disk, lba, segs, nseg, write) ? -EIO : 0;
}

static int block_io(struct ext2_sb_info *sbi, struct ebuf *b, bool write) {
    blk_seg_t seg = { b->data, sbi->bs / sbi->disk->blk_dev.sector_size };

    return ext2_dev_rw(sbi, b->blk, &seg, 1, write);
}

static uint32_t hash_of(uint32_t blk) { return blk * 2654435761u >> (32 - EXT2_BC_HASH_BITS); }

static struct ebuf *find_locked(struct ext2_sb_info *sbi, uint32_t blk) {
    for (struct ebuf *b = sbi->bc_hash[hash_of(blk)]; b; b = b->hnext)
        if (b->blk == blk) return b;
    return NULL;
}

static void lru_unlink(struct ext2_sb_info *sbi, struct ebuf *b) {
    if (b->lprev) b->lprev->lnext = b->lnext; else sbi->bc_lru_head = b->lnext;
    if (b->lnext) b->lnext->lprev = b->lprev; else sbi->bc_lru_tail = b->lprev;
}

static void lru_push(struct ext2_sb_info *sbi, struct ebuf *b) {
    b->lprev = NULL;
    b->lnext = sbi->bc_lru_head;
    if (sbi->bc_lru_head) sbi->bc_lru_head->lprev = b; else sbi->bc_lru_tail = b;
    sbi->bc_lru_head = b;
}

static void dirty_add(struct ext2_sb_info *sbi, struct ebuf *b) {
    if (b->flags & BF_DIRTY) return;
    b->flags |= BF_DIRTY;
    b->dnext = NULL;
    b->dprev = sbi->bc_dirty_tail;
    if (sbi->bc_dirty_tail) sbi->bc_dirty_tail->dnext = b; else sbi->bc_dirty_head = b;
    sbi->bc_dirty_tail = b;
}

static void dirty_remove(struct ext2_sb_info *sbi, struct ebuf *b) {
    if (!(b->flags & BF_DIRTY)) return;
    if (b->dprev) b->dprev->dnext = b->dnext; else sbi->bc_dirty_head = b->dnext;
    if (b->dnext) b->dnext->dprev = b->dprev; else sbi->bc_dirty_tail = b->dprev;
    b->flags &= ~BF_DIRTY;
}

/* Takes b out of the cache and frees it. Unreferenced, not being read or written. */
static void destroy_locked(struct ext2_sb_info *sbi, struct ebuf *b) {
    struct ebuf **pp = &sbi->bc_hash[hash_of(b->blk)];

    while (*pp != b) pp = &(*pp)->hnext;
    *pp = b->hnext;
    lru_unlink(sbi, b);
    dirty_remove(sbi, b);
    sbi->bc_count--;
    kfree(b->data);
    kfree(b);
}

static void unhash_locked(struct ext2_sb_info *sbi, struct ebuf *b) {
    struct ebuf **pp = &sbi->bc_hash[hash_of(b->blk)];

    while (*pp != b) pp = &(*pp)->hnext;
    *pp = b->hnext;
    lru_unlink(sbi, b);
    sbi->bc_count--;
}

/* Sleeps until something in the cache changes state. Entered and left with bc_lock held and interrupts off. */
static void wait_locked(struct ext2_sb_info *sbi) {
    spinlock_release(&sbi->bc_lock);
    drv_wait_uninterruptible(&sbi->bc_wq);
    spinlock_acquire(&sbi->bc_lock);
}

static void evict_one_locked(struct ext2_sb_info *sbi) {
    for (struct ebuf *b = sbi->bc_lru_tail; b; b = b->lprev) {
        if (b->refs || (b->flags & (BF_LOADING | BF_DIRTY | BF_WRITING))) continue;
        destroy_locked(sbi, b);
        return;
    }
}

static struct ebuf *alloc_buf(struct ext2_sb_info *sbi, uint32_t blk) {
    struct ebuf *b = kmalloc(sizeof(*b));

    if (!b) return NULL;
    memset(b, 0, sizeof(*b));
    b->data = kmalloc(sbi->bs);
    if (!b->data) { kfree(b); return NULL; }
    b->blk = blk;
    return b;
}

static void insert_locked(struct ext2_sb_info *sbi, struct ebuf *b) {
    uint32_t h = hash_of(b->blk);

    b->hnext = sbi->bc_hash[h];
    sbi->bc_hash[h] = b;
    lru_push(sbi, b);
    sbi->bc_count++;
}

/* The buffer for blk with a reference; reads it unless `fresh`. */
static struct ebuf *get(struct ext2_sb_info *sbi, uint32_t blk, bool fresh) {
    struct ebuf *spare = NULL, *b;
    uintptr_t fl;

    if (blk < sbi->first_data_block || blk >= sbi->blocks_count) return NULL;
    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    for (;;) {
        b = find_locked(sbi, blk);
        if (b) {
            b->refs++;
            if (b != sbi->bc_lru_head) { lru_unlink(sbi, b); lru_push(sbi, b); }
            while (b->flags & BF_LOADING) wait_locked(sbi);
            if (b->flags & BF_ERROR) {                      /* the reader failed and unhashed it */
                if (--b->refs == 0) { kfree(b->data); kfree(b); }
                b = NULL;
            }
            spinlock_release_irqrestore(&sbi->bc_lock, fl);
            if (spare) { kfree(spare->data); kfree(spare); }
            if (b && fresh) {                               /* the block is being given a new life */
                memset(b->data, 0, sbi->bs);
                eb_dirty(sbi, b);
            }
            return b;
        }
        if (sbi->bc_count >= BC_MAX) evict_one_locked(sbi);
        if (!spare) {
            spinlock_release_irqrestore(&sbi->bc_lock, fl);
            spare = alloc_buf(sbi, blk);
            if (!spare) return NULL;
            fl = spinlock_acquire_irqsave(&sbi->bc_lock);
            continue;                                       /* someone may have loaded it meanwhile */
        }
        break;
    }
    b = spare;
    b->refs = 1;
    b->flags = fresh ? 0 : BF_LOADING;
    insert_locked(sbi, b);
    if (fresh) {
        memset(b->data, 0, sbi->bs);
        dirty_add(sbi, b);
    }
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    if (fresh) return b;

    int rc = block_io(sbi, b, false);
    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    b->flags &= ~BF_LOADING;
    if (rc) {
        b->flags |= BF_ERROR;
        unhash_locked(sbi, b);
        if (--b->refs == 0) { kfree(b->data); kfree(b); }
        b = NULL;
    }
    drv_wake_queue(&sbi->bc_wq);
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    return b;
}

struct ebuf *eb_get(struct ext2_sb_info *sbi, uint32_t blk) { return get(sbi, blk, false); }
struct ebuf *eb_new(struct ext2_sb_info *sbi, uint32_t blk) { return get(sbi, blk, true); }

void eb_put(struct ext2_sb_info *sbi, struct ebuf *b) {
    uintptr_t fl;

    if (!b) return;
    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    b->refs--;
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
}

void eb_dirty(struct ext2_sb_info *sbi, struct ebuf *b) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);

    dirty_add(sbi, b);
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
}

void eb_forget(struct ext2_sb_info *sbi, uint32_t blk, uint32_t n) {
    for (uint32_t k = 0; k < n; k++) {
        uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);
        struct ebuf *b = find_locked(sbi, blk + k);

        while (b && (b->flags & (BF_LOADING | BF_WRITING))) {
            wait_locked(sbi);
            b = find_locked(sbi, blk + k);
        }
        if (b && b->refs == 0) destroy_locked(sbi, b);
        else if (b) dirty_remove(sbi, b);                   /* still held (a bug elsewhere): at least never write it */
        spinlock_release_irqrestore(&sbi->bc_lock, fl);
    }
}

int eb_flush(struct ext2_sb_info *sbi) {
    int result = 0;
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    uint32_t budget = 0;

    for (struct ebuf *b = sbi->bc_dirty_head; b; b = b->dnext) budget++;     /* buffers dirtied during the pass wait for the next one */
    while (budget--) {
        struct ebuf *b = sbi->bc_dirty_head;
        int rc;

        if (!b) break;
        dirty_remove(sbi, b);
        b->flags |= BF_WRITING;
        b->refs++;
        spinlock_release_irqrestore(&sbi->bc_lock, fl);
        rc = block_io(sbi, b, true);
        fl = spinlock_acquire_irqsave(&sbi->bc_lock);
        b->flags &= ~BF_WRITING;
        b->refs--;
        if (rc) { dirty_add(sbi, b); result = rc; }
        drv_wake_queue(&sbi->bc_wq);
    }
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    if (result) LOG_ERROR("write error on block device");
    return result;
}

void eb_free_all(struct ext2_sb_info *sbi) {
    while (sbi->bc_lru_head) {
        struct ebuf *b = sbi->bc_lru_head;

        dirty_remove(sbi, b);
        destroy_locked(sbi, b);
    }
}
