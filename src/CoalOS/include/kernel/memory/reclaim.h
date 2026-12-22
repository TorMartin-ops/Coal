/**
 * @file reclaim.h
 * @brief Memory that caches hold until somebody needs it.
 *
 * A cache of clean data grows into free memory and registers a reclaimer. When low memory runs short, cache_reclaim()
 * frees the entries that were used longest ago, compared over all caches by one clock, so no cache needs a size of its
 * own that a working set could be a little larger than. Reclaim frees clean entries only: it never writes, never
 * sleeps and only tries locks, so it may run wherever memory is allocated, also in the write-back path and in an
 * interrupt handler. What is dirty becomes reclaimable when the flusher or a sync has written it.
 */
#ifndef KERNEL_MEMORY_RECLAIM_H
#define KERNEL_MEMORY_RECLAIM_H

#include <kernel/core/types.h>

#define RECLAIM_NONE  UINT64_MAX
#define RECLAIM_BATCH 32u

struct reclaimer {
    /** Stamp of the oldest entry that can be freed, RECLAIM_NONE without one. A cache may keep a part of itself back
     *  unless `all` is set (nothing else is left). Interrupts are off. Must not wait for a lock. */
    uint64_t (*oldest)(struct reclaimer *r, bool all);
    /** Frees up to n entries of a page each, oldest first; returns how many. Same rules. */
    size_t (*shrink)(struct reclaimer *r, size_t n, bool all);
    void *ctx;
    struct reclaimer *next;
};

extern uint64_t g_cache_clock;

/** The stamp of a use that happens now. Two CPUs may get the same one: the order is only a hint. */
static inline uint64_t cache_use_stamp(void) {
    uint64_t t = __atomic_load_n(&g_cache_clock, __ATOMIC_RELAXED) + 1;

    __atomic_store_n(&g_cache_clock, t, __ATOMIC_RELAXED);
    return t;
}

void reclaimer_register(struct reclaimer *r);
/** When it returns no reclaim uses r any more. Harmless for one that is not registered. */
void reclaimer_unregister(struct reclaimer *r);

/** Frees about n pages of clean cache; returns how many (0: nothing can go, or another CPU is at it). */
size_t cache_reclaim(size_t n);

/** Called by a cache before it adds a page: keeps a sixteenth of low memory free for everybody else. */
void cache_make_room(void);

#endif
