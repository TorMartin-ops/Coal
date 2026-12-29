/**
 * @file ext2_file.c
 * @brief ext2 regular file data: reads and writes through the page cache, truncate, write-back, symlink targets.
 *
 * File pages are keyed by inode number. Everything that touches the pages or the block map of a file runs under
 * the file's inode mutex, so the cache needs no further locking: a page is added only after a miss under that
 * mutex. Blocks are allocated when a page is written, not when it is flushed, so write-back only reads the map.
 * Write-back clears a page's dirty flag before the disk write; a write that races with it dirties the page again.
 * The pages outlive the in-memory inode (only deleting the file drops them): an inode that is read again adopts them,
 * and until then a sync reaches the dirty ones through the cache's dirty list.
 */
#define LOG_MODULE "ext2"
#include <kernel/process/cred.h>
#include <kernel/core/log.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/debug/racecheck.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/mapcache.h>
#include <kernel/memory/uaccess.h>
#include <kernel/lib/string.h>
#include "ext2_priv.h"

#define PG       PC_PAGE_SIZE
#define RA_INIT  4u
#define RA_MAX   32u                    /* pages: 128 KiB */
#define IO_SEGS  40u
#define FAST_READ_MAX 65536           /* the most ext2_read_fast copies with interrupts off */

static uint32_t blocks_per_page(const struct ext2_sb_info *sbi) { return PG / sbi->bs; }

static void note_page(struct ext2_inode_info *ei, uint32_t idx) {
    if (idx + 1 > ei->page_hi) ei->page_hi = idx + 1;
}

static void note_dirty(struct ext2_inode_info *ei, uint32_t idx) {
    if (idx < ei->dirty_lo) ei->dirty_lo = idx;
    if (idx + 1 > ei->dirty_hi) ei->dirty_hi = idx + 1;
}

/* An inode that was read from the disk again finds the pages its last in-memory life left in the cache: every page
 * up to the end of the file may be there, and any of them may be dirty. */
void ext2_pages_adopt(struct inode *i) {
    struct ext2_inode_info *ei = EI(i);

    ei->page_hi = (uint32_t)(((uint64_t)i->size + PG - 1) / PG);
    ei->dirty_lo = 0;
    ei->dirty_hi = ei->page_hi;
}

void ext2_drop_pages(struct inode *i) {
    struct ext2_inode_info *ei = EI(i);

    pc_drop(ei->sbi, (uint32_t)i->ino, 0, ei->page_hi);
    ei->page_hi = 0;
    ei->dirty_lo = ~0u;
    ei->dirty_hi = 0;
}

/* ---- disk I/O of a run of pages ------------------------------------------------------------------------------------ */

struct io {
    struct ext2_sb_info *sbi;
    blk_seg_t seg[IO_SEGS];
    unsigned ns;
    uint32_t start, next;               /* first block of the command, and the one that would continue it */
    bool write;
    int rc;
    blk_batch_t *batch;                 /* set: the commands go out together and io_wait() waits for them */
    unsigned more, cur;                 /* batches behind batch[0] that go out with it, and the one being filled */
};

static void io_flush(struct io *io) {
    if (io->batch && io->batch[io->cur].n == BLK_BATCH_MAX && io->cur < io->more) io->cur++;
    if (io->ns && !io->rc)
        io->rc = io->batch ? ext2_dev_start(io->sbi, &io->batch[io->cur], io->start, io->seg, io->ns, io->write)
                           : ext2_dev_rw(io->sbi, io->start, io->seg, io->ns, io->write);
    io->ns = 0;
}

/* Sends what is collected and waits for every command of the batch; the memory may be let go afterwards. */
static void io_wait(struct io *io) {
    io_flush(io);
    for (unsigned k = 0; io->batch && k <= io->cur; k++)
        if (disk_batch_wait(io->sbi->disk, &io->batch[k]) && !io->rc) io->rc = -EIO;
    io->cur = 0;
}

/* One block of memory goes to or comes from disk block pb; neighbours on disk share a command. */
static void io_add(struct io *io, uint32_t pb, uint8_t *mem) {
    uint32_t sectors = io->sbi->bs / io->sbi->disk->blk_dev.sector_size;

    if (io->ns && (pb != io->next || io->ns == IO_SEGS)) io_flush(io);
    if (!io->ns) io->start = pb;
    if (io->ns && (uint8_t *)io->seg[io->ns - 1].buf + (size_t)io->seg[io->ns - 1].sectors * io->sbi->disk->blk_dev.sector_size == mem)
        io->seg[io->ns - 1].sectors += sectors;
    else io->seg[io->ns++] = (blk_seg_t){ mem, sectors };
    io->next = pb + 1;
}

/* ---- pages ----------------------------------------------------------------------------------------------------------- */

/* A new page of the file; when memory is short, write out this file and give back what can go. */
static pc_page_t *page_new(struct inode *i, uint32_t idx) {
    struct ext2_inode_info *ei = EI(i);
    pc_page_t *p = pc_add(ei->sbi, (uint32_t)i->ino, idx);

    if (!p) {
        ext2_writeback(ei->sbi, i);
        p = pc_add(ei->sbi, (uint32_t)i->ino, idx);
    }
    if (p) note_page(ei, idx);
    return p;
}

/* Page idx of the file, which is not cached: read it from disk, and with it the next pages when the reads look
 * sequential. Holes and the bytes behind the end of the file read as zeros. */
static pc_page_t *page_read(struct inode *i, uint32_t idx) {
    struct ext2_inode_info *ei = EI(i);
    struct ext2_sb_info *sbi = ei->sbi;
    uint32_t bpp = blocks_per_page(sbi), last = (uint32_t)(((uint64_t)i->size + PG - 1) / PG);
    uint32_t win = idx == ei->ra_next ? MIN(MAX(ei->ra_win * 2, RA_INIT), RA_MAX) : 1;
    pc_page_t *pg[RA_MAX];
    unsigned np = 0;
    struct io io = { .sbi = sbi };
    int rc = 0;

    ei->ra_win = win;
    for (; np < win && (np == 0 || idx + np < last); np++) {
        if (np) {
            pc_page_t *q = pc_find(sbi, (uint32_t)i->ino, idx + np);

            if (q) { pc_put(q); break; }
        }
        pg[np] = np ? pc_add(sbi, (uint32_t)i->ino, idx + np) : page_new(i, idx);
        if (!pg[np]) break;
        note_page(ei, idx + np);
    }
    if (!np) return NULL;
    for (unsigned k = 0; k < np && !rc; k++) {
        for (uint32_t j = 0; j < bpp; j++) {
            uint32_t lblk = (idx + k) * bpp + j, pb = 0;
            uint8_t *mem = pg[k]->data + (size_t)j * sbi->bs;

            if ((uint64_t)lblk * sbi->bs < (uint64_t)i->size) rc = ext2_bmap(i, lblk, false, &pb);
            if (rc) break;
            if (pb) io_add(&io, pb, mem); else memset(mem, 0, sbi->bs);
        }
    }
    io_flush(&io);
    if (!rc) rc = io.rc;
    if (!rc && (uint64_t)(idx + np) * PG > (uint64_t)i->size) {      /* the page with the end of the file: zeros behind it */
        uint64_t last_pg = (uint64_t)i->size / PG;

        if (last_pg >= idx && last_pg < idx + np) {
            uint32_t in = (uint32_t)((uint64_t)i->size % PG);

            memset(pg[last_pg - idx]->data + in, 0, PG - in);
        }
    }
    for (unsigned k = 1; k < np; k++) pc_put(pg[k]);
    if (rc) {
        pc_put(pg[0]);
        pc_drop(sbi, (uint32_t)i->ino, idx, idx + np);
        return NULL;
    }
    return pg[0];
}

static pc_page_t *page_get(struct inode *i, uint32_t idx) {
    pc_page_t *p = pc_find(EI(i)->sbi, (uint32_t)i->ino, idx);

    return p ? p : page_read(i, idx);
}

/* Page idx for a write of [in, in+n): pages that are overwritten whole, or lie behind the end, need no disk read.
 * *raw is set when the page is new and holds nothing yet (the caller is about to fill all of it). */
static pc_page_t *page_for_write(struct inode *i, uint32_t idx, uint32_t in, uint32_t n, bool *raw) {
    pc_page_t *p = pc_find(EI(i)->sbi, (uint32_t)i->ino, idx);

    *raw = false;
    if (p) return p;
    if ((uint64_t)idx * PG < (uint64_t)i->size && !(in == 0 && n == PG)) return page_read(i, idx);
    p = page_new(i, idx);
    if (p && n != PG) memset(p->data, 0, PG);
    else if (p) *raw = true;
    return p;
}

/* Writes the dirty pages of the file in [dirty_lo, dirty_hi); the caller holds the inode mutex or owns the inode. */
static int flush_inode(struct inode *i) {
    struct ext2_inode_info *ei = EI(i);
    struct ext2_sb_info *sbi = ei->sbi;
    uint32_t bpp = blocks_per_page(sbi), lo = ei->dirty_lo, hi = MIN(ei->dirty_hi, ei->page_hi);
    int result = 0;

    ei->dirty_lo = ~0u;
    ei->dirty_hi = 0;
    for (uint32_t idx = lo; idx < hi; ) {
        pc_page_t *pg[RA_MAX];
        unsigned np = 0;
        blk_batch_t batch = { 0 };
        struct io io = { .sbi = sbi, .write = true, .batch = &batch };
        int rc = 0;

        while (np < RA_MAX && idx + np < hi) {
            pc_page_t *p = pc_find(sbi, (uint32_t)i->ino, idx + np);

            if (!p) { if (np) break; idx++; continue; }
            if (!p->dirty) { pc_put(p); if (np) break; idx++; continue; }
            pg[np++] = p;
        }
        if (!np) continue;
        for (unsigned k = 0; k < np; k++) {
            pc_mark_clean(pg[k]);                           /* a racing write dirties it again */
            for (uint32_t j = 0; j < bpp && !rc; j++) {
                uint32_t pb = 0;

                rc = ext2_bmap(i, (idx + k) * bpp + j, false, &pb);
                if (!rc && pb) io_add(&io, pb, pg[k]->data + (size_t)j * sbi->bs);
            }
        }
        io_wait(&io);
        if (!rc) rc = io.rc;
        for (unsigned k = 0; k < np; k++) {
            if (rc) pc_mark_dirty(pg[k]);
            pc_put(pg[k]);
        }
        if (rc) {
            result = rc;
            note_dirty(ei, idx);
            note_dirty(ei, idx + np - 1);
        }
        idx += np;
    }
    return result;
}

/* ---- write-back of the whole volume ---------------------------------------------------------------------------------
 * A sync of many small files used to be one write command per file, although files made one after the other lie
 * next to each other on the disk. Here one command is collected across files: the pages stay pinned and their files
 * stay locked until the command has been written, which is exactly what flush_inode guarantees for one file. More
 * than one inode mutex is held only by taking the further ones with trylock; when that fails the command so far is
 * written and everything released first, so this never waits for a lock while holding another.
 *
 * Write-back and deletion. Write-back holds a reference to every file of the command while the disk works. A file
 * that loses its last name and its last user in that time would otherwise be deleted by write-back's own iput, after
 * the command: unlink() or close() would have returned with the file's blocks and inode still in use, and a statfs,
 * or a write on a full volume, right behind it would not see the space (with all the files of one submit, up to
 * a hundred and sixty at a time). So the references are told apart: write-back marks the files it holds (wb_held, and
 * wb_pick while it is still taking the reference), and whoever gives up a reference to a file without names
 * (ext2_put_deleted, called with no locks) first waits until write-back has let go of it. The mark and the count
 * change together under wb_lock on both sides, so of the two the deleter is always the last and does the deletion
 * itself, before it returns. */

#define WB_PAGES  64u
#define WB_INODES 40u
#define WB_LARGE  4u                                        /* so many times as much while memory is not short: a megabyte */
#define WB_BATCHES 2u                                       /* ... and commands of small files for more than one batch */

struct wb {
    struct io io;
    pc_page_t **pg;
    struct inode **ino;                                     /* locked and referenced; the last one is being collected */
    unsigned max_pages, max_inodes;
    unsigned np, ni;
    size_t total;                                           /* pages taken so far */
    int result;
    blk_batch_t batch[];                                    /* the commands of one submit go out together */
};

/* Every submit is a notification, an interrupt and a wait. Write-back must also work when memory is short: then a small one. */
static struct wb *wb_new(struct ext2_sb_info *sbi) {
    for (unsigned scale = WB_LARGE; scale; scale = scale > 1 ? 1 : 0) {
        unsigned nb = scale > 1 ? WB_BATCHES : 1;
        size_t head = sizeof(struct wb) + nb * sizeof(blk_batch_t), size = head + scale * (WB_PAGES + WB_INODES) * sizeof(void *);
        struct wb *wb = scale > 1 ? kmalloc_spare(size) : kmalloc(size);

        if (!wb) continue;
        memset(wb, 0, head);
        wb->max_pages = scale * WB_PAGES;
        wb->max_inodes = scale * WB_INODES;
        wb->pg = (pc_page_t **)((char *)wb + head);
        wb->ino = (struct inode **)(wb->pg + wb->max_pages);
        wb->io = (struct io){ .sbi = sbi, .write = true, .batch = wb->batch, .more = nb - 1 };
        return wb;
    }
    return NULL;
}

/* A reference for write-back of the volume, announced by number before the inode is looked up. */
static int wb_iget(struct ext2_sb_info *sbi, uint32_t ino, struct inode **out) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->wb_lock);
    int rc;

    sbi->wb_pick = ino;
    spinlock_release_irqrestore(&sbi->wb_lock, fl);
    rc = ext2_iget(sbi, ino, out);
    fl = spinlock_acquire_irqsave(&sbi->wb_lock);
    if (!rc) EI(*out)->wb_held++;
    sbi->wb_pick = 0;
    spinlock_release_irqrestore(&sbi->wb_lock, fl);
    drv_wake_queue(&sbi->wb_wq);                            /* who waited for the number now waits for the mark */
    return rc;
}

static void wb_iput(struct inode *i) {
    struct ext2_sb_info *sbi = EI(i)->sbi;
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->wb_lock);
    bool last;

    EI(i)->wb_held--;
    last = inode_unref(i);
    spinlock_release_irqrestore(&sbi->wb_lock, fl);
    if (last) inode_destroy(i);                             /* nobody waited for it: a file that only left the dentry cache */
}

void ext2_put_deleted(struct inode *i) {
    struct ext2_sb_info *sbi = EI(i)->sbi;
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->wb_lock);
    bool last;

    while (EI(i)->wb_held || sbi->wb_pick == (uint32_t)i->ino) {
        spinlock_release(&sbi->wb_lock);
        drv_wait_uninterruptible(&sbi->wb_wq);              /* interrupts stay off from the look to the sleep */
        spinlock_acquire(&sbi->wb_lock);
    }
    last = inode_unref(i);
    spinlock_release_irqrestore(&sbi->wb_lock, fl);
    if (last) inode_destroy(i);
}

/* Writes what has been collected and lets go of the pages and the files (not of the last file with keep_last). */
static void wb_submit(struct wb *wb, bool keep_last) {
    unsigned stay = keep_last && wb->ni ? 1 : 0;

    io_wait(&wb->io);
    if (wb->io.rc) {                                        /* give up on this data rather than spin on it forever */
        if (!wb->result) LOG_ERROR("file data could not be written (%d)", wb->io.rc);
        wb->result = wb->io.rc;
        wb->io.rc = 0;
    }
    for (unsigned k = 0; k < wb->np; k++) pc_put(wb->pg[k]);
    wb->np = 0;
    for (unsigned k = 0; k + stay < wb->ni; k++) mutex_unlock(&wb->ino[k]->lock);
    for (unsigned k = 0; k + stay < wb->ni; k++) wb_iput(wb->ino[k]);  /* may end the inode: with none of the others locked */
    if (wb->ni > stay) drv_wake_queue(&wb->io.sbi->wb_wq);
    if (stay) wb->ino[0] = wb->ino[wb->ni - 1];
    wb->ni = stay;
}

/* Adds the dirty pages of i (locked, the last file of wb) to the command. */
static void wb_inode(struct wb *wb, struct inode *i) {
    struct ext2_inode_info *ei = EI(i);
    struct ext2_sb_info *sbi = ei->sbi;
    uint32_t bpp = blocks_per_page(sbi), lo = ei->dirty_lo, hi = MIN(ei->dirty_hi, ei->page_hi);

    ei->dirty_lo = ~0u;
    ei->dirty_hi = 0;
    for (uint32_t idx = lo; idx < hi; idx++) {
        pc_page_t *p = pc_find(sbi, (uint32_t)i->ino, idx);

        if (!p) continue;
        if (!p->dirty) { pc_put(p); continue; }
        if (wb->np == wb->max_pages) wb_submit(wb, true);
        pc_mark_clean(p);                                   /* a racing write dirties it again */
        wb->pg[wb->np++] = p;
        wb->total++;
        for (uint32_t j = 0; j < bpp; j++) {
            uint32_t pb = 0;
            int rc = ext2_bmap(i, idx * bpp + j, false, &pb);

            if (rc) { if (!wb->result) LOG_ERROR("inode %u: block map could not be read (%d)", (uint32_t)i->ino, rc); wb->result = rc; break; }
            if (!pb) continue;
            io_add(&wb->io, pb, p->data + (size_t)j * sbi->bs);     /* a block that is no neighbour starts the next command */
        }
    }
}

static int writeback_all(struct ext2_sb_info *sbi, size_t limit) {
    struct wb *wb = wb_new(sbi);

    if (!wb) return -ENOMEM;
    for (;;) {
        pc_page_t *p = pc_first_dirty(sbi);
        struct inode *i;
        uint32_t ino, idx, short_of = sbi->bc_nomem;
        int rc;

        if (!p || wb->total >= limit) { if (p) pc_put(p); break; }
        ino = p->key;
        idx = p->idx;
        pc_put(p);
        rc = wb_iget(sbi, ino, &i);
        if (rc == -ENOMEM || (rc && sbi->bc_nomem != short_of)) {       /* the owner is there, but not the memory to look at it */
            wb->result = -ENOMEM;
            break;
        }
        if (rc) {                                           /* the owner is gone: its pages are dead */
            pc_drop(sbi, ino, idx, idx + 1);
            continue;
        }
        if (wb->ni == wb->max_inodes || !mutex_trylock(&i->lock)) {
            wb_submit(wb, false);
            mutex_lock(&i->lock);
        }
        wb->ino[wb->ni++] = i;
        wb_inode(wb, i);
        p = pc_find(sbi, ino, idx);                         /* progress guard: the page that started this must be clean */
        if (p) { if (p->dirty) pc_mark_clean(p); pc_put(p); }
    }
    wb_submit(wb, false);
    int result = wb->result;
    kfree(wb);
    return result;
}

int ext2_writeback(struct ext2_sb_info *sbi, struct inode *only) { return only ? flush_inode(only) : writeback_all(sbi, SIZE_MAX); }
int ext2_writeback_some(struct ext2_sb_info *sbi, size_t pages) { return writeback_all(sbi, pages); }

/* ---- read and write -------------------------------------------------------------------------------------------------- */

/* relatime: a read sets the access time only when that is behind the last change. */
static bool atime_due(const struct inode *i) {
    return !EI(i)->sbi->rdonly && (i->atime.sec < i->mtime.sec || i->atime.sec < i->ctime.sec ||
                                   (i->atime.sec == i->mtime.sec && i->atime.nsec <= i->mtime.nsec));
}

/* ext2_read() of pages that are all cached, without the big kernel lock (syscall_fast.h). The inode's mutex keeps the pages, the size
 * and the read-ahead state still, as in ext2_read(); a miss, a disk write for the access time or a large read is left to that. */
long ext2_read_fast(vnode_t *v, off_t pos, void *ubuf, size_t len) {
    struct inode *i = v->inode;
    size_t done = 0;
    long rc = FAST_BACK;

    if (mc_has_dirty(i) || !mutex_fast_lock(&i->lock)) return FAST_BACK;     /* pages written through a mapping go to the file first */
    if (pos >= i->size) { rc = 0; goto out; }
    if ((int64_t)len > i->size - pos) len = (size_t)(i->size - pos);
    if (len > FAST_READ_MAX || atime_due(i)) goto out;
    while (done < len) {
        uint32_t idx = (uint32_t)((uint64_t)(pos + (off_t)done) / PG), in = (uint32_t)((uint64_t)(pos + (off_t)done) % PG);
        size_t n = MIN(len - done, (size_t)(PG - in)), left;
        pc_page_t *p = pc_find(EI(i)->sbi, (uint32_t)i->ino, idx);

        if (!p) goto out;
        racecheck_range(p->data + in, n, false, (uintptr_t)__builtin_return_address(0));       /* the copy below is assembly */
        left = _raw_copy_to_user((uint8_t *)ubuf + done, p->data + in, n);
        pc_put(p);
        if (left) goto out;                                 /* the page of the buffer must be made first */
        done += n;
    }
    EI(i)->ra_next = (uint32_t)((uint64_t)(pos + (off_t)done - 1) / PG) + 1;
    rc = (long)done;
out:
    mutex_fast_unlock(&i->lock);
    return rc;
}

ssize_t ext2_read(vnode_t *v, off_t pos, void *buf, size_t len) {
    struct inode *i = v->inode;
    struct ext2_inode_info *ei = EI(i);
    size_t done = 0;
    int err = 0;

    mutex_lock(&i->lock);
    if (pos >= i->size) { mutex_unlock(&i->lock); return 0; }
    if ((int64_t)len > i->size - pos) len = (size_t)(i->size - pos);
    while (done < len) {
        uint32_t idx = (uint32_t)((uint64_t)(pos + (off_t)done) / PG), in = (uint32_t)((uint64_t)(pos + (off_t)done) % PG);
        size_t n = MIN(len - done, (size_t)(PG - in));
        pc_page_t *p = page_get(i, idx);

        if (!p) { err = -EIO; break; }
        memcpy((uint8_t *)buf + done, p->data + in, n);
        pc_put(p);
        ei->ra_next = idx + 1;
        done += n;
    }
    if (done && atime_due(i)) {
        ktime_now(&i->atime);
        ext2_write_inode(i);
    }
    mutex_unlock(&i->lock);
    return done ? (ssize_t)done : err;
}

ssize_t ext2_write(vnode_t *v, off_t pos, const void *buf, size_t len) {
    struct inode *i = v->inode;
    struct ext2_inode_info *ei = EI(i);
    struct ext2_sb_info *sbi = ei->sbi;
    uint32_t bpp = blocks_per_page(sbi);
    size_t done = 0;
    int err = 0;

    if (!len) return 0;
    if (sbi->rdonly || sbi->shut) return -EROFS;
    eb_writers_enter(sbi);
    mutex_lock(&i->lock);
    while (done < len) {
        uint64_t at = (uint64_t)pos + done;
        uint32_t idx = (uint32_t)(at / PG), in = (uint32_t)(at % PG);
        size_t n = MIN(len - done, (size_t)(PG - in));
        bool raw;
        pc_page_t *p = page_for_write(i, idx, in, (uint32_t)n, &raw);
        uint32_t mapped = 0;

        if (!p) { err = -ENOMEM; break; }
        for (uint32_t b = in / sbi->bs; b <= (in + (uint32_t)n - 1) / sbi->bs && !err; b++) {
            uint32_t pb;

            err = ext2_bmap(i, idx * bpp + b, true, &pb);
            if (!err) mapped++;
        }
        if (err) {                                          /* no room (or no disk) part of the way through the page */
            if (raw) memset(p->data, 0, PG);                /* the page stays cached: it must not keep what the allocator left in it */
            if (mapped) {                                   /* blocks mapped before the failure get the page's bytes, */
                pc_mark_dirty(p);                           /* not whatever the disk held in them */
                note_dirty(ei, idx);
            }
            pc_put(p);
            break;
        }
        memcpy(p->data + in, (const uint8_t *)buf + done, n);
        pc_mark_dirty(p);
        note_dirty(ei, idx);
        pc_put(p);
        done += n;
        if ((int64_t)(at + n) > i->size) i->size = (int64_t)(at + n);
    }
    if (done) {
        if (!capable(CAP_FSETID)) {
            uintptr_t fl = spinlock_acquire_irqsave(&ei->flock);

            i->mode &= ~(uint32_t)(S_ISUID | ((i->mode & 0010) ? S_ISGID : 0));
            spinlock_release_irqrestore(&ei->flock, fl);
        }
        ext2_touch(i, true);
        ext2_write_inode(i);
    }
    mutex_unlock(&i->lock);
    eb_writers_leave(sbi);
    /* Too much waits for the disk. Each writer used to write out its own file here, so once a tree of small files had filled
     * the allowance, every further file cost a request that its writer waited for. The flush thread takes all of them, many
     * files to a request; a writer that gets too far ahead of it does the same work itself. */
    if (done && pc_too_dirty(true)) ext2_sync_fs(sbi);
    else if (done && pc_too_dirty(false)) fs_flush_soon();
    return done ? (ssize_t)done : err;
}

/* Sets the size with the inode mutex held: shrinking zeroes the rest of the last page, drops the pages behind it and
 * frees the blocks; growing only moves the end (the new range is a hole). */
int ext2_set_size(struct inode *i, uint64_t len) {
    struct ext2_inode_info *ei = EI(i);
    struct ext2_sb_info *sbi = ei->sbi;
    uint64_t old = (uint64_t)i->size;

    if (len < old) {
        uint32_t keep = (uint32_t)((len + PG - 1) / PG), bpp = blocks_per_page(sbi);

        if (len % PG) {
            uint32_t idx = (uint32_t)(len / PG), pb = 0;
            pc_page_t *p = pc_find(sbi, (uint32_t)i->ino, idx);

            for (uint32_t j = 0; !p && j < bpp; j++)
                if (!ext2_bmap(i, idx * bpp + j, false, &pb) && pb) { p = page_read(i, idx); break; }
            if (p) {
                memset(p->data + len % PG, 0, PG - len % PG);
                pc_mark_dirty(p);
                note_dirty(ei, idx);
                pc_put(p);
            }
        }
        pc_drop(sbi, (uint32_t)i->ino, keep, ei->page_hi);
        if (ei->page_hi > keep) ei->page_hi = MAX(keep, (uint32_t)(len / PG) + 1);
        i->size = (int64_t)len;
        ext2_touch(i, true);
        ext2_write_inode(i);
        return ext2_truncate_blocks(i, (uint32_t)((len + sbi->bs - 1) / sbi->bs));
    }
    i->size = (int64_t)len;
    ext2_touch(i, true);
    return ext2_write_inode(i);
}

int ext2_truncate(vnode_t *v, off_t len) {
    struct inode *i = v->inode;
    int rc;

    if (EI(i)->sbi->rdonly || EI(i)->sbi->shut) return -EROFS;
    mutex_lock(&i->lock);
    rc = ext2_set_size(i, (uint64_t)len);
    mutex_unlock(&i->lock);
    return rc;
}

int ext2_fsync(vnode_t *v) { return ext2_sync_fs(EI(v->inode)->sbi); }

/* ---- symbolic links --------------------------------------------------------------------------------------------------- */

/* The target of a symbolic link: kept in i_block when short (a "fast" link), else in the first blocks of the file. */
int ext2_symlink_read(struct inode *i, char *buf, size_t size) {
    struct ext2_inode_info *ei = EI(i);
    struct ext2_sb_info *sbi = ei->sbi;
    size_t len = (size_t)i->size, done = 0;

    if (len > size) len = size;
    if (ei->i_blocks == 0) {
        if (i->size > (int64_t)sizeof(ei->blk)) return -EIO;
        memcpy(buf, ei->blk, len);
        return (int)len;
    }
    while (done < len) {
        uint32_t pb;
        struct ebuf *b;
        size_t n = MIN(len - done, (size_t)sbi->bs);

        if (ext2_bmap(i, (uint32_t)(done / sbi->bs), false, &pb) || !pb) return -EIO;
        b = eb_get(sbi, pb);
        if (!b) return -EIO;
        memcpy(buf + done, b->data, n);
        eb_put(sbi, b);
        done += n;
    }
    return (int)done;
}
