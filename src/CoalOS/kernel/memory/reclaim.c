/**
 * @file reclaim.c
 * @brief Gives the memory of clean cache entries back, oldest first over all caches (see reclaim.h).
 */
#include <kernel/memory/reclaim.h>
#include <kernel/memory/buddy.h>
#include <kernel/cpu/ipi.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/sync/spinlock.h>

#define LOW_FREE_DIV 16         /* caches stop growing when less than 1/16 of low memory is free */
#define STEP         8          /* entries taken from one cache before the ages are compared again */
#define WAIT_MS      100        /* far longer than anybody holds one of the locks, also on a host that stops a virtual CPU */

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

/* One pass over the caches. Returns what it freed, RECLAIM_BUSY if that is nothing and some lock was taken. */
static size_t reclaim_once(size_t n) {
    size_t freed = 0;
    bool busy = false;
    uintptr_t fl;

    if (!spinlock_try_acquire_irqsave(&g_lock, &fl)) return RECLAIM_BUSY;
    for (int all = 0; all < 2 && freed < n && !busy; all++) {   /* what a cache keeps back is not asked for on a guess */
        for (;;) {
            struct reclaimer *best = NULL;
            uint64_t age = RECLAIM_LOCKED;
            size_t got;

            for (struct reclaimer *r = g_list; r; r = r->next) {
                uint64_t a = r->oldest(r, all);

                if (a == RECLAIM_LOCKED) busy = true;
                else if (a < age) { age = a; best = r; }
            }
            if (!best) break;
            got = best->shrink(best, n - freed < STEP ? n - freed : STEP, all);
            freed += got;
            if (!got) busy = true;                          /* it had something a moment ago */
            if (!got || freed >= n) break;
        }
    }
    spinlock_release_irqrestore(&g_lock, fl);
    return freed || !busy ? freed : RECLAIM_BUSY;
}

/* The wait serves the requests of other CPUs: the holder of a lock may itself be waiting for this CPU to flush its TLB
 * (the debug heap unmaps what a cache frees), and the caller may have interrupts off. While the big kernel lock covers all
 * kernel code no other CPU can hold these locks and nothing ever waits here. */
size_t cache_reclaim(size_t n) {
    size_t got = reclaim_once(n);

    if (got == RECLAIM_BUSY) {
        uint64_t deadline = timer_uptime_ms() + WAIT_MS;

        do {
            ipi_poll();
            asm volatile("pause" ::: "memory");
            got = reclaim_once(n);
        } while (got == RECLAIM_BUSY && timer_uptime_ms() < deadline);
    }
    return got;
}

void cache_make_room(void) {
    if (buddy_free_pages_count(ZONE_LOW) < buddy_total_pages(ZONE_LOW) / LOW_FREE_DIV) reclaim_once(STEP);
}
