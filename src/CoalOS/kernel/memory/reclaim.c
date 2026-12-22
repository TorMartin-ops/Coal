/**
 * @file reclaim.c
 * @brief Gives the memory of clean cache entries back, oldest first over all caches (see reclaim.h).
 */
#include <kernel/memory/reclaim.h>
#include <kernel/memory/buddy.h>
#include <kernel/sync/spinlock.h>

#define LOW_FREE_DIV 16         /* caches stop growing when less than 1/16 of low memory is free */
#define STEP         8          /* entries taken from one cache before the ages are compared again */

uint64_t g_cache_clock;
static spinlock_t g_lock;       /* the list, and every reclaimer on it while one runs; zero-initialised: unlocked */
static struct reclaimer *g_list;

void reclaimer_register(struct reclaimer *r) {
    uintptr_t fl = spinlock_acquire_irqsave(&g_lock);

    r->next = g_list;
    g_list = r;
    spinlock_release_irqrestore(&g_lock, fl);
}

void reclaimer_unregister(struct reclaimer *r) {
    uintptr_t fl = spinlock_acquire_irqsave(&g_lock);

    for (struct reclaimer **pp = &g_list; *pp; pp = &(*pp)->next)
        if (*pp == r) { *pp = r->next; break; }
    spinlock_release_irqrestore(&g_lock, fl);
}

size_t cache_reclaim(size_t n) {
    size_t freed = 0;
    uintptr_t fl;

    if (!spinlock_try_acquire_irqsave(&g_lock, &fl)) return 0;
    for (int all = 0; all < 2 && freed < n; all++) {
        for (;;) {
            struct reclaimer *best = NULL;
            uint64_t age = RECLAIM_NONE;
            size_t got;

            for (struct reclaimer *r = g_list; r; r = r->next) {
                uint64_t a = r->oldest(r, all);

                if (a < age) { age = a; best = r; }
            }
            if (!best) break;
            got = best->shrink(best, n - freed < STEP ? n - freed : STEP, all);
            freed += got;
            if (!got || freed >= n) break;
        }
    }
    spinlock_release_irqrestore(&g_lock, fl);
    return freed;
}

void cache_make_room(void) {
    if (buddy_free_pages_count(ZONE_LOW) < buddy_total_pages(ZONE_LOW) / LOW_FREE_DIV) cache_reclaim(STEP);
}
