/* Stall diagnosis: with coal.ext2wd=SECONDS a kernel thread logs who holds and who waits for the ext2 locks. */
#define LOG_MODULE "ext2wd"
#include <kernel/core/cmdline.h>
#include <kernel/core/log.h>
#include <kernel/drivers/virtio/virtio_blk.h>
#include <kernel/process/process.h>
#include <kernel/process/scheduler.h>
#include <kernel/lib/string.h>
#include "ext2_priv.h"

static struct ext2_sb_info *g_sbi;
static uint32_t g_period_ms;                 /* 0 until started */

/* 0 not on a queue of ours, 1 sync_lock, 2 cache and writers gate, 3 inode lock (*ino), 4 another queue. */
static int where(const struct ext2_sb_info *sbi, const drv_waitq_t *q, uint32_t *ino) {
    if (!q) return 0;
    if (q == &sbi->sync_lock.waiters) return 1;
    if (q == &sbi->bc_wq) return 2;
    for (uint32_t h = 0; h < (1u << EXT2_HASH_BITS); h++)
        for (struct inode *i = sbi->ihash[h]; i; i = EI(i)->hnext)
            if (q == &i->lock.waiters) { *ino = (uint32_t)i->ino; return 3; }
    return 4;
}

static void dump(struct ext2_sb_info *sbi) {
    LOG_ERROR("sync_lock %s owner pid %u; gate: %u writers, hold %d; flushing %d; dirty head %p",
              sbi->sync_lock.locked ? "held" : "free", sbi->sync_owner, sbi->wr_active, sbi->wr_hold, sbi->bc_flushing,
              (void *)sbi->bc_dirty_head);
    for (uint32_t h = 0; h < (1u << EXT2_HASH_BITS); h++)
        for (struct inode *i = sbi->ihash[h]; i; i = EI(i)->hnext)
            if (i->lock.locked) LOG_ERROR("inode %u lock held", (unsigned)i->ino);
    virtio_blk_log_state();
    uintptr_t fl = tasklist_lock();
    for (pcb_t *p = process_all(); p; p = p->all_next) {
        uint32_t ino = 0;
        int w = where(sbi, p->task.wait_q, &ino);

        LOG_ERROR("pid %u %s state %d wait %d inode %u", p->pid, p->name, (int)p->task.state, w, ino);
    }
    tasklist_unlock(fl);
}

static void watchdog(void) {
    for (;;) {
        sleep_ms(g_period_ms);
        dump(g_sbi);
    }
}

void ext2_debug_start(struct ext2_sb_info *sbi) {
    char v[16];

    if (g_sbi || !cmdline_get("coal.ext2wd", 0, v, sizeof v)) return;
    g_sbi = sbi;
    for (const char *c = v; *c >= '0' && *c <= '9'; c++) g_period_ms = g_period_ms * 10 + (uint32_t)(*c - '0');
    g_period_ms *= 1000;
    if (!process_spawn_kernel("ext2wd", watchdog)) LOG_WARN("no watchdog thread");
}
