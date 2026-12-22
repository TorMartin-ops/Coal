/**
 * @file ext2_buf.c
 * @brief Block cache of the ext2 driver: superblock, group descriptors, bitmaps, inode tables, indirect blocks,
 *        directories and symbolic link targets. File data lives in the page cache instead.
 *
 * Buffers are indexed by block number. A change marks the buffer dirty; ext2_sync_fs() writes the dirty buffers
 * oldest change first. Where one block must not reach the disk before another (the inode before the directory
 * entry that names it, a new directory block before the inode that points at it, the inode before the bitmap that
 * frees its blocks) the code states it with eb_order(), and eb_flush() writes the earlier block first. A cycle
 * between buffers (two operations that want opposite orders) is broken where it closes.
 * A new directory or indirect block would be such a cycle every time (it goes before the inode that points at it, and
 * its entries go after the inodes they name, often in the same block of the inode table), so it is written twice:
 * empty, ahead of everything else in the flush, and with its contents in its turn (eb_first).
 * The cache lock is never held across I/O: a buffer being read or written is marked and other users wait for it.
 */
#define LOG_MODULE "ext2"
#include <kernel/core/log.h>
#include <kernel/fs/vfs/cachestat.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/memory/buddy.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/paging.h>
#include <kernel/memory/reclaim.h>
#include <kernel/lib/string.h>
#include "ext2_priv.h"

#define BF_LOADING 1u
#define BF_DIRTY   2u
#define BF_WRITING 4u
#define BF_ERROR   8u
#define BF_PENDING 16u      /* claimed by eb_flush, not written yet */
#define BF_READY   32u      /* ... and its dependencies are on the disk: this round writes it */
#define EB_BLK     0x3fffffffu  /* a dependency holds a block number and, in its top bits, how much it is worth: */
#define EB_PRIO(d) ((d) >> 30)  /* 0 keeps the bitmaps tidy, 1 an ordinary ordering, 2 protects data from being lost */
#define BC_KEEP_SHARE 16u       /* buffers for 1/16 of low memory go only when no file page is left to go */
#define EB_AHEAD   16u          /* blocks that one miss in an inode table reads (64 KiB with 4 KiB blocks) */
#define FIRST_BYTES 28672u      /* first sectors of new blocks: 56 to a batch (write_first) */
#define EB_RUN     32u          /* neighbouring blocks that a flush writes with one command */

struct cachestat g_cs_buffer;

int ext2_dev_rw(struct ext2_sb_info *sbi, uint32_t blk, const blk_seg_t *segs, unsigned nseg, bool write) {
    uint64_t lba = (uint64_t)blk * sbi->bs / sbi->disk->blk_dev.sector_size;

    return disk_rw_sg(sbi->disk, lba, segs, nseg, write) ? -EIO : 0;
}

int ext2_dev_start(struct ext2_sb_info *sbi, blk_batch_t *b, uint32_t blk, const blk_seg_t *segs, unsigned nseg, bool write) {
    uint64_t lba = (uint64_t)blk * sbi->bs / sbi->disk->blk_dev.sector_size;

    return disk_batch_add(sbi->disk, b, lba, segs, nseg, write) ? -EIO : 0;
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

/* The LRU list holds exactly the buffers that reclaim may take: whoever changes a buffer's references or state settles it.
 * So the tail is the buffer to drop, and an empty list means that nothing can go, without a look at the busy ones. When
 * they stayed on the list, a search walked over all of them with interrupts off (6,889 dirty buffers in a small guest),
 * and so did the next allocation. */
static void settle(struct ext2_sb_info *sbi, struct ebuf *b) {
    bool idle = !b->refs && !b->first && !(b->flags & (BF_LOADING | BF_DIRTY | BF_WRITING));

    if (idle == b->on_lru) return;
    b->on_lru = idle;
    if (idle) {
        b->used = cache_use_stamp();
        lru_push(sbi, b);
    } else {
        lru_unlink(sbi, b);
    }
}

static void dirty_add(struct ext2_sb_info *sbi, struct ebuf *b) {
    if (b->flags & BF_DIRTY) return;
    b->flags |= BF_DIRTY;
    g_cs_buffer.dirty++;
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
    g_cs_buffer.dirty--;
}

static void first_add(struct ext2_sb_info *sbi, struct ebuf *b, uint8_t kind) {
    b->first = kind;
    b->fnext = NULL;
    b->fprev = sbi->bc_first_tail;
    if (sbi->bc_first_tail) sbi->bc_first_tail->fnext = b; else sbi->bc_first_head = b;
    sbi->bc_first_tail = b;
}

static void first_remove(struct ext2_sb_info *sbi, struct ebuf *b) {
    if (!b->first) return;
    if (b->fprev) b->fprev->fnext = b->fnext; else sbi->bc_first_head = b->fnext;
    if (b->fnext) b->fnext->fprev = b->fprev; else sbi->bc_first_tail = b->fprev;
    b->first = 0;
}

/* Takes b out of the cache and frees it. Unreferenced, not being read or written. */
static void destroy_locked(struct ext2_sb_info *sbi, struct ebuf *b) {
    struct ebuf **pp = &sbi->bc_hash[hash_of(b->blk)];

    while (*pp != b) pp = &(*pp)->hnext;
    *pp = b->hnext;
    if (b->on_lru) lru_unlink(sbi, b);
    dirty_remove(sbi, b);
    first_remove(sbi, b);
    sbi->bc_count--;
    g_cs_buffer.count--;
    kfree(b->dep);
    kfree(b->data);
    kfree(b);
}

static void unhash_locked(struct ext2_sb_info *sbi, struct ebuf *b) {
    struct ebuf **pp = &sbi->bc_hash[hash_of(b->blk)];

    while (*pp != b) pp = &(*pp)->hnext;
    *pp = b->hnext;                                         /* its reader holds it: it is not on the LRU list */
    sbi->bc_count--;
    g_cs_buffer.count--;
}

/* Sleeps until something in the cache changes state. Entered and left with bc_lock held and interrupts off. */
static void wait_locked(struct ext2_sb_info *sbi) {
    spinlock_release(&sbi->bc_lock);
    drv_wait_uninterruptible(&sbi->bc_wq);
    spinlock_acquire(&sbi->bc_lock);
}

/* ---- giving memory back ------------------------------------------------------------------------------------------------
 * The cache has no size of its own. A fixed limit made one of two sandboxes with the same tree many times slower than the
 * other: dirty buffers are never dropped, so a tree whose metadata was still dirty stayed cached above the limit, while
 * a flush at the wrong moment made the same buffers clean, the limit applied, and from then on a walk (which visits the
 * blocks in the same order each time, the order an LRU list drops them in) missed on every single one, for good. Now the
 * buffers stay until low memory is short, and then the ones used longest ago go, compared with the file pages (reclaim.h).
 * What the cache keeps to the end is the metadata of a modest tree: it costs one waited-for request per block to read
 * again, and reading one large file should not push it out. */

static uint64_t reclaim_oldest(struct reclaimer *r, bool all) {
    struct ext2_sb_info *sbi = r->ctx;
    uint64_t age = RECLAIM_NONE;
    struct ebuf *b;

    if (!spinlock_try_acquire(&sbi->bc_lock)) return RECLAIM_LOCKED;
    if ((all || sbi->bc_count > sbi->bc_keep) && (b = sbi->bc_lru_tail) != NULL) age = b->used;
    spinlock_release(&sbi->bc_lock);
    return age;
}

static size_t reclaim_shrink(struct reclaimer *r, size_t n, bool all) {
    struct ext2_sb_info *sbi = r->ctx;
    size_t freed = 0, per = PAGE_SIZE / sbi->bs;             /* blocks to a page */
    struct ebuf *b;

    if (!spinlock_try_acquire(&sbi->bc_lock)) return 0;
    while (freed < n * per && (all || sbi->bc_count > sbi->bc_keep) && (b = sbi->bc_lru_tail) != NULL) {
        destroy_locked(sbi, b);
        g_cs_buffer.evicted++;
        freed++;
    }
    spinlock_release(&sbi->bc_lock);
    return (freed + per - 1) / per;
}

int eb_cache_start(struct ext2_sb_info *sbi) {
    sbi->bc_keep = (uint32_t)((uint64_t)buddy_total_pages(ZONE_LOW) * PAGE_SIZE / BC_KEEP_SHARE / sbi->bs);
    sbi->bc_image = kmalloc(sbi->bs + FIRST_BYTES);
    if (!sbi->bc_image) return -ENOMEM;
    memset(sbi->bc_image, 0, sbi->bs);
    sbi->bc_reclaim = (struct reclaimer){ .oldest = reclaim_oldest, .shrink = reclaim_shrink, .ctx = sbi };
    reclaimer_register(&sbi->bc_reclaim);
    return 0;
}

static struct ebuf *alloc_buf(struct ext2_sb_info *sbi, uint32_t blk) {
    struct ebuf *b;

    cache_make_room();
    b = kmalloc(sizeof(*b));
    if (b) memset(b, 0, sizeof(*b));
    if (!b || !(b->data = kmalloc(sbi->bs))) {
        kfree(b);
        sbi->bc_nomem++;
        return NULL;
    }
    b->blk = blk;
    return b;
}

static void insert_locked(struct ext2_sb_info *sbi, struct ebuf *b) {
    uint32_t h = hash_of(b->blk);

    b->hnext = sbi->bc_hash[h];
    sbi->bc_hash[h] = b;
    sbi->bc_count++;
    g_cs_buffer.count++;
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
            if (b->on_lru) settle(sbi, b);
            g_cs_buffer.hits++;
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
    if (!fresh) g_cs_buffer.misses++;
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

/* eb_get for a block of a table that is used front to back (an inode table): when blk is not cached, the blocks
 * behind it, up to `end` and to the first one that is cached, are read with it in one command. Without this the
 * first touch of every 16 inodes is a disk request of its own, which the caller waits for. A read error in the row
 * is not the caller's: the block that was asked for is then read alone. */
struct ebuf *eb_get_ahead(struct ext2_sb_info *sbi, uint32_t blk, uint32_t end) {
    struct ebuf *run[EB_AHEAD], *b;
    blk_seg_t seg[EB_AHEAD];
    uint32_t want = MIN(end > blk ? end - blk : 1u, EB_AHEAD), have = 0, n = 0;
    uintptr_t fl;
    int rc;

    if (blk < sbi->first_data_block || end > sbi->blocks_count || want < 2) return eb_get(sbi, blk);
    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    b = find_locked(sbi, blk);
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    if (b) return eb_get(sbi, blk);
    while (have < want && (run[have] = alloc_buf(sbi, blk + have)) != NULL) have++;
    if (!have) return NULL;
    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    while (n < have && !find_locked(sbi, blk + n)) {
        run[n]->refs = 1;
        run[n]->flags = BF_LOADING;
        insert_locked(sbi, run[n]);
        seg[n] = (blk_seg_t){ run[n]->data, sbi->bs / sbi->disk->blk_dev.sector_size };
        n++;
    }
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    for (uint32_t k = n; k < have; k++) { kfree(run[k]->data); kfree(run[k]); }
    if (!n) return eb_get(sbi, blk);                        /* somebody else is reading it */
    g_cs_buffer.misses++;                                   /* one for the row: the rest was not asked for yet */
    rc = ext2_dev_rw(sbi, blk, seg, n, false);
    if (rc && n > 1) {                                      /* a bad block further on must not fail the one that was asked for */
        fl = spinlock_acquire_irqsave(&sbi->bc_lock);
        for (uint32_t k = 1; k < n; k++) {
            run[k]->flags = (run[k]->flags & ~BF_LOADING) | BF_ERROR;
            unhash_locked(sbi, run[k]);
            if (--run[k]->refs == 0) { kfree(run[k]->data); kfree(run[k]); }
        }
        drv_wake_queue(&sbi->bc_wq);
        spinlock_release_irqrestore(&sbi->bc_lock, fl);
        n = 1;
        rc = block_io(sbi, run[0], false);
    }
    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    for (uint32_t k = 0; k < n; k++) {
        run[k]->flags &= ~BF_LOADING;
        if (k) { run[k]->refs--; settle(sbi, run[k]); }     /* cached, not held */
    }
    b = run[0];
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
struct ebuf *eb_new(struct ext2_sb_info *sbi, uint32_t blk) { return get(sbi, blk, true); }

void eb_put(struct ext2_sb_info *sbi, struct ebuf *b) {
    uintptr_t fl;

    if (!b) return;
    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    if (!--b->refs && !(b->flags & BF_DIRTY)) settle(sbi, b);
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
}

void eb_dirty(struct ext2_sb_info *sbi, struct ebuf *b) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);

    dirty_add(sbi, b);
    if (b->on_lru) settle(sbi, b);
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
        else if (b) { dirty_remove(sbi, b); first_remove(sbi, b); }     /* still held (a bug elsewhere): at least never write it */
        spinlock_release_irqrestore(&sbi->bc_lock, fl);
    }
}

/* Makes sure that n more dependencies fit in l, which the caller holds. */
static int dep_room(struct ext2_sb_info *sbi, struct ebuf *l, uint16_t n) {
    for (;;) {
        uint32_t *bigger, *old;
        uint16_t cap;
        uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);

        cap = l->dep_cap ? (uint16_t)(l->dep_cap * 2) : 16;
        if (l->ndep + n <= l->dep_cap) { spinlock_release_irqrestore(&sbi->bc_lock, fl); return 0; }
        spinlock_release_irqrestore(&sbi->bc_lock, fl);
        bigger = kmalloc(cap * sizeof(*bigger));
        if (!bigger) return -ENOMEM;
        fl = spinlock_acquire_irqsave(&sbi->bc_lock);
        old = bigger;
        if (cap > l->dep_cap) {                             /* nobody else was here meanwhile */
            if (l->ndep) memcpy(bigger, l->dep, l->ndep * sizeof(bigger[0]));
            old = l->dep;
            l->dep = bigger;
            l->dep_cap = cap;
        }
        spinlock_release_irqrestore(&sbi->bc_lock, fl);
        kfree(old);
    }
}

int eb_order_room(struct ext2_sb_info *sbi, uint32_t later, uint16_t n) {
    struct ebuf *l = eb_get(sbi, later);
    int rc = l ? dep_room(sbi, l, n) : -ENOMEM;

    eb_put(sbi, l);
    return rc;
}

static void order(struct ext2_sb_info *sbi, uint32_t later, uint32_t earlier, uint32_t prio, bool settle_next) {
    struct ebuf *l, *e;
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);

    e = find_locked(sbi, earlier);
    if (!e || !(e->flags & (BF_DIRTY | BF_WRITING)) || later == earlier) { spinlock_release_irqrestore(&sbi->bc_lock, fl); return; }
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    l = eb_get(sbi, later);
    if (!l) return;
    earlier |= prio << 30;
    for (;;) {
        fl = spinlock_acquire_irqsave(&sbi->bc_lock);
        for (uint16_t k = 0; k < l->ndep; k++) {
            if ((l->dep[k] & EB_BLK) != (earlier & EB_BLK)) continue;
            if (EB_PRIO(earlier) > EB_PRIO(l->dep[k])) { l->dep[k] = earlier; if (settle_next) sbi->bc_strong++; }   /* the stronger reason stays */
            goto done;
        }
        if (l->ndep < l->dep_cap) { l->dep[l->ndep++] = earlier; if (settle_next) sbi->bc_strong++; goto done; }
        spinlock_release_irqrestore(&sbi->bc_lock, fl);
        if (dep_room(sbi, l, 1)) { eb_put(sbi, l); return; }    /* no memory: lost, as it would be without it. Where that costs data the caller made room first */
    }
done:
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    eb_put(sbi, l);
}

void eb_order(struct ext2_sb_info *sbi, uint32_t later, uint32_t earlier) { order(sbi, later, earlier, 1, false); }
void eb_order_weak(struct ext2_sb_info *sbi, uint32_t later, uint32_t earlier) { order(sbi, later, earlier, 0, false); }
void eb_order_strong(struct ext2_sb_info *sbi, uint32_t later, uint32_t earlier) { order(sbi, later, earlier, 2, true); }
void eb_order_keep(struct ext2_sb_info *sbi, uint32_t later, uint32_t earlier) { order(sbi, later, earlier, 2, false); }

int eb_write_now(struct ext2_sb_info *sbi, struct ebuf *b) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    int rc;

    while (b->flags & BF_WRITING) wait_locked(sbi);
    dirty_remove(sbi, b);
    b->flags |= BF_WRITING;
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    rc = block_io(sbi, b, true);
    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    b->flags &= ~BF_WRITING;
    if (rc) dirty_add(sbi, b);
    drv_wake_queue(&sbi->bc_wq);
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    return rc;
}

/* ---- the first version of new blocks -------------------------------------------------------------------------------------
 * A pointer to a directory or indirect block must not reach the disk before the block holds something valid: after a power
 * cut the old content of the block would be read as names or as block numbers. Writing every new block at once and waiting
 * for it made each mkdir a disk request of its own (3,192 of the 3,369 that a cp -a of a source tree waited for). Instead
 * the block is put on a list, and a flush writes the empty form of all of them, in batches, before any other metadata.
 * What the cache holds by then (names of inodes that are not on the disk yet) is not what is written: the image is made
 * here. A flush that is already on its way took the list when it started, and may be about to write the block that gets the
 * pointer, so while one runs a new block is written at once, as before. */

int eb_first(struct ext2_sb_info *sbi, struct ebuf *b, uint8_t kind) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    bool later = !sbi->bc_flushing;

    if (later) {
        dirty_remove(sbi, b);                               /* the empty form is all there is to write until it changes again */
        if (!b->first) first_add(sbi, b, kind);
    }
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    return later ? 0 : eb_write_now(sbi, b);
}

/* The first sector of the empty form of b; everything behind it is zero. */
static void first_sector(const struct ext2_sb_info *sbi, const struct ebuf *b, uint8_t *to) {
    struct ext2_dirent *de = (struct ext2_dirent *)to;

    memset(to, 0, sbi->disk->blk_dev.sector_size);
    if (b->first == EB_FIRST_DIR) de->rec_len = (uint16_t)sbi->bs;
    if (b->first != EB_FIRST_DOTS) return;
    memcpy(to, b->data, EXT2_DIR_REC_LEN(1) + EXT2_DIR_REC_LEN(2));     /* these two entries never move */
    de = (struct ext2_dirent *)(to + EXT2_DIR_REC_LEN(1));
    de->rec_len = (uint16_t)(sbi->bs - EXT2_DIR_REC_LEN(1));
}

/* Writes the first version of the blocks on the list, from memory that was set aside at mount: first sectors, and one block
 * of zeros that all of them share. The caller has set bc_flushing, so the list does not grow; a block that is freed
 * meanwhile leaves it. Not yet on the disk when this returns: the caller flushes the disk. */
static int write_first(struct ext2_sb_info *sbi) {
    uint32_t ss = sbi->disk->blk_dev.sector_size, rest = sbi->bs / ss - 1, cap = MIN(FIRST_BYTES / ss, BLK_BATCH_MAX);
    uint8_t *heads = sbi->bc_image + sbi->bs;
    int result = 0;

    for (;;) {
        struct ebuf *set[BLK_BATCH_MAX];
        blk_seg_t seg[EB_RUN];
        blk_batch_t batch = { 0 };
        uint32_t n = 0;
        uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);
        int rc;

        for (struct ebuf *b = sbi->bc_first_head; b && n < cap; b = b->fnext) {
            b->refs++;
            b->flags |= BF_WRITING;
            first_sector(sbi, b, heads + n * ss);
            set[n++] = b;
        }
        spinlock_release_irqrestore(&sbi->bc_lock, fl);
        if (!n) break;
        for (uint32_t k = 0, nr; k < n; k += nr) {          /* directories made one after the other are often neighbours */
            uint32_t ns = 0;

            for (nr = 0; ns + 2 <= EB_RUN && k + nr < n && set[k + nr]->blk == set[k]->blk + nr; nr++) {
                seg[ns++] = (blk_seg_t){ heads + (k + nr) * ss, 1 };
                if (rest) seg[ns++] = (blk_seg_t){ sbi->bc_image, rest };
            }
            ext2_dev_start(sbi, &batch, set[k]->blk, seg, ns, true);
        }
        rc = disk_batch_wait(sbi->disk, &batch);
        for (uint32_t k = 0; rc && k < n; k++) {            /* one bad block must not cost the others: each on its own */
            seg[0] = (blk_seg_t){ heads + k * ss, 1 };
            seg[1] = (blk_seg_t){ sbi->bc_image, rest };
            if (!ext2_dev_rw(sbi, set[k]->blk, seg, rest ? 2 : 1, true)) continue;
            LOG_ERROR("new block %u could not be written", set[k]->blk);
            result = -EIO;                                  /* given up, like file data that cannot be written */
        }
        fl = spinlock_acquire_irqsave(&sbi->bc_lock);
        for (uint32_t k = 0; k < n; k++) {
            set[k]->flags &= ~BF_WRITING;
            first_remove(sbi, set[k]);
            set[k]->refs--;
            settle(sbi, set[k]);
        }
        drv_wake_queue(&sbi->bc_wq);
        spinlock_release_irqrestore(&sbi->bc_lock, fl);
    }
    return result;
}

/* ---- changes that the disk must see late -------------------------------------------------------------------------------
 * A rename over an existing file wants two orders at once: the directory entry after the inode it now names, and the end of
 * the old inode after the entry has let go of it. The two inodes are often in one block of the inode table, and then no order
 * of the two blocks is right: a power cut between them left the name on an inode that was already dead, and both versions of
 * the file were lost. So the old inode's slot is held back: until the block with the entry is on the disk, the inode table
 * goes out with the slot as it was, and once more afterwards. The rename and a flush keep out of each other's way
 * (eb_writers_enter), so what a flush writes has the whole rename in it. */
struct ebuf_hold {
    struct ebuf_hold *next;
    uint32_t blk, off, len, until;
    bool named;                                             /* `until` is written (not yet flushed to the medium) */
    uint8_t old[];
};

/* Asked for before anything is changed: without the memory the operation fails, it does not go ahead without the order. */
int eb_hold(struct ext2_sb_info *sbi, uint32_t blk, uint32_t off, uint32_t len, uint32_t until, struct ebuf_hold **out) {
    struct ebuf_hold *h = kmalloc(sizeof(*h) + len);
    struct ebuf *b = h ? eb_get(sbi, blk) : NULL;
    uintptr_t fl;

    if (!b) { kfree(h); return -ENOMEM; }
    *h = (struct ebuf_hold){ .blk = blk, .off = off, .len = len, .until = until };
    memcpy(h->old, b->data + off, len);
    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    h->next = sbi->bc_holds;                                /* the newest first: of two for one slot the older image counts */
    sbi->bc_holds = h;
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    eb_put(sbi, b);
    *out = h;
    return 0;
}

/* The change that h was taken for did not happen. The caller is between eb_writers_enter and eb_writers_leave: no flush has seen h. */
void eb_hold_cancel(struct ext2_sb_info *sbi, struct ebuf_hold *h) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);

    for (struct ebuf_hold **pp = &sbi->bc_holds; *pp; pp = &(*pp)->next)
        if (*pp == h) { *pp = h->next; break; }
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    kfree(h);
}

/* Ends the holds that are over: `named` ones, or those of one slot that gets a new owner. */
static void holds_end(struct ext2_sb_info *sbi, bool named, uint32_t blk, uint32_t off) {
    struct ebuf_hold *gone = NULL;
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);

    for (struct ebuf_hold **pp = &sbi->bc_holds, *h; (h = *pp) != NULL; ) {
        if (named ? !h->named : h->blk != blk || h->off != off) { pp = &h->next; continue; }
        *pp = h->next;
        h->next = gone;
        gone = h;
    }
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    while (gone) { struct ebuf_hold *h = gone; gone = h->next; kfree(h); }
}

void eb_unhold(struct ext2_sb_info *sbi, uint32_t blk, uint32_t off) { if (sbi->bc_holds) holds_end(sbi, false, blk, off); }

static uint8_t *spare_image(const struct ext2_sb_info *sbi) { return sbi->bc_image + sbi->bs; }

/* The memory to write b from: its data, or a copy with the held slots as they were (let go by image_done). NULL when there is
 * no memory for the copy; with `spare` the caller has made sure that spare_image() is free, and that is used then. (Writing
 * the data instead would give up the order in the one place that keeps it.) */
static uint8_t *held_image(struct ext2_sb_info *sbi, struct ebuf *b, bool spare) {
    struct ebuf_hold *h;
    uint8_t *img;
    uintptr_t fl;

    if (!sbi->bc_holds) return b->data;
    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    for (h = sbi->bc_holds; h && h->blk != b->blk; ) h = h->next;
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    if (!h) return b->data;
    img = kmalloc(sbi->bs);
    if (!img && spare) img = spare_image(sbi);
    if (!img) return NULL;
    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    memcpy(img, b->data, sbi->bs);
    for (h = sbi->bc_holds; h; h = h->next) if (h->blk == b->blk) memcpy(img + h->off, h->old, h->len);
    b->image = img;
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    return img;
}

/* What was written instead of b's data is done with; the real contents are still to be written. */
static void image_done(struct ext2_sb_info *sbi, struct ebuf *b) {
    if (!b->image) return;
    if (b->image != spare_image(sbi)) kfree(b->image);
    b->image = NULL;
    dirty_add(sbi, b);
}

void eb_writers_enter(struct ext2_sb_info *sbi) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);

    while (sbi->wr_hold) wait_locked(sbi);
    sbi->wr_active++;
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
}

void eb_writers_leave(struct ext2_sb_info *sbi) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);

    if (!--sbi->wr_active) drv_wake_queue(&sbi->bc_wq);
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
}

void eb_writers_stop(struct ext2_sb_info *sbi) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);

    sbi->wr_hold = true;
    while (sbi->wr_active) wait_locked(sbi);
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
}

void eb_writers_go(struct ext2_sb_info *sbi) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);

    sbi->wr_hold = false;
    drv_wake_queue(&sbi->bc_wq);
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
}

/* Writes dirty buffers: all of them, those of the allocator that wait for nothing (EARLY, see eb_flush_begin), or (STRONG) those holding a top-value ordering plus what they wait for. They are
 * written in rounds: the buffers whose dependencies are not waiting any more go out together, then the disk is
 * flushed, so that a drive that reorders its cache never lands a dependent block before the block it depends on.
 * Buffers that nothing orders go out in the first round, oldest change first. */
enum which { ALL, STRONG, EARLY };

/* A bitmap or a block of group descriptors. */
static bool is_alloc_block(const struct ext2_sb_info *sbi, uint32_t blk) {
    const struct ext2_group *grp = &sbi->grp[(blk - sbi->first_data_block) / sbi->blocks_per_group];

    return blk == grp->block_bitmap || blk == grp->inode_bitmap ||
           (blk > sbi->first_data_block && blk <= sbi->first_data_block + sbi->gdt_blocks);
}

/* Whether nothing that b waits for is still to be written. */
static bool waits_for_none(struct ext2_sb_info *sbi, const struct ebuf *b) {
    for (uint16_t d = 0; d < b->ndep; d++) {
        struct ebuf *dep = find_locked(sbi, b->dep[d] & EB_BLK);

        if (dep && dep != b && (dep->flags & BF_DIRTY)) return false;
    }
    return true;
}

/* A command of a flush round: the buffers it writes. */
struct fcmd {
    struct ebuf *run[EB_RUN];
    uint32_t nr;
};

/* The commands of a batch are done (rc: the batch's first error, which then counts for all of them). */
static void round_done(struct ext2_sb_info *sbi, struct ebuf **set, struct fcmd *cmds, unsigned nc, int rc, uint32_t *left,
                       int *result) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);

    for (unsigned c = 0; c < nc; c++) {
        for (uint32_t r = 0; r < cmds[c].nr; r++) {
            struct ebuf *b = cmds[c].run[r];

            b->flags &= ~(BF_WRITING | BF_PENDING);
            if (b->ndep > b->dep_claimed) memmove(b->dep, b->dep + b->dep_claimed, (b->ndep - b->dep_claimed) * sizeof(b->dep[0]));
            b->ndep = (uint16_t)(b->ndep - b->dep_claimed);   /* orderings recorded during the write still stand */
            b->dep_claimed = 0;
            b->refs--;
            for (struct ebuf_hold *h = rc ? NULL : sbi->bc_holds; h; h = h->next) if (h->until == b->blk) h->named = true;
            image_done(sbi, b);
            if (rc) { dirty_add(sbi, b); *result = rc; }
            settle(sbi, b);
            set[b->slot] = NULL;                            /* not ours any more: a forget may free it */
            (*left)--;
        }
    }
    drv_wake_queue(&sbi->bc_wq);
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
}

static int flush_set(struct ext2_sb_info *sbi, enum which which) {
    bool strong = which == STRONG;
    struct ebuf **set;
    uint32_t n = 0, left, cap;
    int result = 0;
    struct fcmd one, *cmds;                                 /* without memory for a batch: one command at a time */
    unsigned nc = 0, ncmds;
    blk_batch_t batch = { 0 };
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);

    for (struct ebuf *b = sbi->bc_dirty_head; b; b = b->dnext) n++;
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    if (!n) return 0;
    cap = n + 16;                                           /* buffers dirtied meanwhile wait for the next flush */
    set = kmalloc(cap * sizeof(*set));
    if (!set) return -ENOMEM;
    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    n = 0;
    if (which == ALL) sbi->bc_strong = 0;
    for (struct ebuf *b = sbi->bc_dirty_head; b && n < cap; ) {
        struct ebuf *next = b->dnext;
        bool take = which == ALL || (which == EARLY && is_alloc_block(sbi, b->blk) && waits_for_none(sbi, b));

        for (uint16_t d = 0; strong && d < b->ndep; d++) if (EB_PRIO(b->dep[d]) == 2) take = true;
        if (take) {
            dirty_remove(sbi, b);
            b->flags |= BF_WRITING | BF_PENDING;
            b->refs++;
            set[n++] = b;
        }
        b = next;
    }
    for (uint32_t k = 0; strong && k < n; k++) {            /* what the claimed buffers wait for goes out with them */
        for (uint16_t d = 0; d < set[k]->ndep && n < cap; d++) {
            struct ebuf *dep = find_locked(sbi, set[k]->dep[d] & EB_BLK);

            if (!dep || !(dep->flags & BF_DIRTY) || (dep->flags & (BF_WRITING | BF_LOADING))) continue;
            dirty_remove(sbi, dep);
            dep->flags |= BF_WRITING | BF_PENDING;
            dep->refs++;
            set[n++] = dep;
        }
    }
    if (strong) sbi->bc_strong = 0;
    for (uint32_t k = 0; k < n; k++) { set[k]->dep_claimed = set[k]->ndep; set[k]->slot = k; }
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    cmds = kmalloc(BLK_BATCH_MAX * sizeof(*cmds));
    ncmds = cmds ? BLK_BATCH_MAX : 1;
    if (!cmds) cmds = &one;
    left = n;
    while (left) {
        uint32_t ready = 0;

        fl = spinlock_acquire_irqsave(&sbi->bc_lock);
        for (uint32_t pass = 0; pass < 3 && !ready; pass++) {   /* a cycle gives up the cheapest dependencies first */
            for (uint32_t k = 0; k < n; k++) {              /* what is ready is decided before this round writes anything */
                struct ebuf *b = set[k];
                bool go = true;

                if (!b || !(b->flags & BF_PENDING)) continue;     /* written ones may be gone: eb_forget frees what nobody holds */
                for (uint16_t d = 0; d < b->dep_claimed; d++) {
                    struct ebuf *dep = find_locked(sbi, b->dep[d] & EB_BLK);

                    if (dep && dep != b && (dep->flags & BF_PENDING) && EB_PRIO(b->dep[d]) >= pass) go = false;
                }
                if (go) { b->flags |= BF_READY; ready++; }
            }
        }
        if (!ready) {                                       /* a cycle that nothing can give up: the oldest buffer breaks it */
            for (uint32_t k = 0; k < n; k++)
                if (set[k] && (set[k]->flags & BF_PENDING)) { set[k]->flags |= BF_READY; break; }
        }
        spinlock_release_irqrestore(&sbi->bc_lock, fl);
        for (uint32_t k = 0; k < n; k++) {
            struct ebuf **run, *b = set[k], *nb;
            blk_seg_t seg[EB_RUN];
            uint32_t nr = 1, first;

            if (!b || !(b->flags & BF_READY)) continue;
            /* The buffers of a round do not depend on each other, so the ready neighbours of this block go out with it
             * in one command: the blocks of an inode table that a burst of creates dirtied lie in a row. For the same
             * reason the commands of a round go out together (cmds: one batch, waited for at once) and may reach the
             * disk in any order; the flush after the round orders them before the next one. */
            run = cmds[nc].run;
            fl = spinlock_acquire_irqsave(&sbi->bc_lock);
            run[0] = b;
            b->flags &= ~BF_READY;
            while (nr < EB_RUN && (nb = find_locked(sbi, run[nr - 1]->blk + 1)) != NULL && (nb->flags & BF_READY)) {
                nb->flags &= ~BF_READY;
                run[nr++] = nb;
            }
            while (nr < EB_RUN && (nb = find_locked(sbi, run[0]->blk - 1)) != NULL && (nb->flags & BF_READY)) {
                nb->flags &= ~BF_READY;
                memmove(run + 1, run, nr * sizeof(run[0]));
                run[0] = nb;
                nr++;
            }
            spinlock_release_irqrestore(&sbi->bc_lock, fl);
            first = run[0]->blk;
            for (uint32_t r = 0; r < nr; r++) {
                uint8_t *mem = held_image(sbi, run[r], false);

                if (!mem && r) {                            /* no memory: this command ends here, the rest is ready for another */
                    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
                    for (uint32_t q = r; q < nr; q++) run[q]->flags |= BF_READY;
                    spinlock_release_irqrestore(&sbi->bc_lock, fl);
                    nr = r;
                    break;
                }
                if (!mem) {                                 /* ... not even for one: the spare image, once nothing uses it */
                    if (nc) {
                        round_done(sbi, set, cmds, nc, disk_batch_wait(sbi->disk, &batch) ? -EIO : 0, &left, &result);
                        memmove(cmds[0].run, run, nr * sizeof(run[0]));
                        run = cmds[0].run;
                        nc = 0;
                    }
                    mem = held_image(sbi, run[0], true);
                }
                seg[r] = (blk_seg_t){ mem, sbi->bs / sbi->disk->blk_dev.sector_size };
            }
            cmds[nc].nr = nr;
            ext2_dev_start(sbi, &batch, first, seg, nr, true);      /* an error comes back from the wait */
            if (++nc == ncmds) {
                round_done(sbi, set, cmds, nc, disk_batch_wait(sbi->disk, &batch) ? -EIO : 0, &left, &result);
                nc = 0;
            }
        }
        if (nc) {
            round_done(sbi, set, cmds, nc, disk_batch_wait(sbi->disk, &batch) ? -EIO : 0, &left, &result);
            nc = 0;
        }
        if (left && disk_flush(sbi->disk) && !result) result = -EIO;
    }
    kfree(set);
    if (cmds != &one) kfree(cmds);
    if (result) LOG_ERROR("write error on block device");
    return result;
}

/* A flush has two halves with a flush of the disk between them, which the caller makes. The first half writes what must be
 * on the disk before any pointer to it and itself points at nothing that is new: the first version of new blocks, and the
 * bitmaps and descriptors that wait for nothing (a bit is set before the pointer to its block; bits that were cleared
 * wait for the inode that gave the block up and go in the second half). A sync writes the file data before the same
 * flush of the disk, so that small files cost one wait less. */
int eb_flush_begin(struct ext2_sb_info *sbi) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    int rc, early;

    while (sbi->bc_flushing) wait_locked(sbi);
    sbi->bc_flushing = true;
    sbi->bc_seq++;
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    rc = write_first(sbi);
    early = flush_set(sbi, EARLY);
    return rc ? rc : early;
}

/* The second half: everything else, or only what eb_order_strong ties together. Returns the first error, `begun` (of the
 * first half and the disk flush) before its own. */
int eb_flush_end(struct ext2_sb_info *sbi, int begun, bool strong) {
    int rc = flush_set(sbi, strong ? STRONG : ALL);
    uintptr_t fl;

    if (sbi->bc_holds && !rc) {                             /* the entries are out: now the inodes that they let go of */
        if (disk_flush(sbi->disk)) rc = -EIO;
        else { holds_end(sbi, true, 0, 0); rc = flush_set(sbi, strong ? STRONG : ALL); }
    }
    fl = spinlock_acquire_irqsave(&sbi->bc_lock);
    sbi->bc_flushing = false;
    drv_wake_queue(&sbi->bc_wq);
    spinlock_release_irqrestore(&sbi->bc_lock, fl);
    return begun ? begun : rc;
}

int eb_flush(struct ext2_sb_info *sbi) {
    int rc = eb_flush_begin(sbi);

    if (disk_flush(sbi->disk) && !rc) rc = -EIO;
    return eb_flush_end(sbi, rc, false);
}

void eb_free_all(struct ext2_sb_info *sbi) {
    reclaimer_unregister(&sbi->bc_reclaim);
    for (unsigned h = 0; h < 1u << EXT2_BC_HASH_BITS; h++)
        while (sbi->bc_hash[h]) destroy_locked(sbi, sbi->bc_hash[h]);
    while (sbi->bc_holds) { struct ebuf_hold *h = sbi->bc_holds; sbi->bc_holds = h->next; kfree(h); }
    kfree(sbi->bc_image);
}
