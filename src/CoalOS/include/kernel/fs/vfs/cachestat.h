/**
 * @file cachestat.h
 * @brief Counters of the file system caches and of the disk commands behind them, shown in /proc/cachestat.
 *
 * Each counter belongs to the file that defines it and is changed under that cache's own lock (the disk counters are
 * atomic), so counting costs an increment of a word that is close by. Readers take no lock: a snapshot can be a few events old.
 */
#ifndef CACHESTAT_H
#define CACHESTAT_H

#include <kernel/core/types.h>

struct cachestat {
    uint64_t hits, misses;
    uint64_t evicted;           /* clean entries dropped to make room */
    uint64_t count, dirty;      /* entries now */
};

extern struct cachestat g_cs_dentry;    /* dcache.c: names; count is the unused ones, which the limit is about */
extern struct cachestat g_cs_buffer;    /* ext2_buf.c: metadata blocks of all ext2 volumes */
extern struct cachestat g_cs_page;      /* page_cache.c: 4 KiB pages of file data; a miss includes probes of the read-ahead */

struct diskstat { uint64_t reads, read_sectors, writes, write_sectors; };
extern struct diskstat g_ds;            /* disk.c: commands of the file systems, all disks */

#endif
