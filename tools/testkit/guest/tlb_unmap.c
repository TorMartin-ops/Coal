/* Stale TLB entries on other CPUs after munmap and mprotect. Helper threads (one per other CPU) keep reading and writing an 8-page area
 * while the main thread changes it; a generation number says what the area must hold or allow:
 *  - remap: the main thread fills the area with a round value, then munmaps it and maps fresh zero pages at the same address. A helper
 *    that reads the old round value after the new mapping was published used a stale entry for a freed frame.
 *  - protect: the main thread makes the area read-only. A helper write that does not fault after that was published went through a
 *    stale writable entry; the main thread also checks that the area does not change any more.
 * Half of the helper iterations make a system call first, so that helpers are also caught inside the kernel (waiting for the big kernel
 * lock) when the change happens. Copy-on-write across CPUs is tlb_cow's. With the argument `count` the test prints the shootdowns and
 * IPIs per munmap and per mprotect from /proc/bklstat (Coal only; not deterministic). */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include "check.h"

#define PAGES    8
#define AREA     (PAGES * 4096)
#define ROUNDS   200
#define MAX_HELP 7
#define PBASE    1000000L          /* generations of the protect phase start here: a helper takes the phase from the generation it read */

static uint8_t *g_area;
static volatile long g_gen;                 /* 0: changing; remap: odd = holds the round value, even = fresh zero pages; protect (PBASE+): odd = writable */
static volatile int g_mode, g_stop;         /* 0 remap, 1 protect: what helpers do while the generation is 0 */
static volatile long g_seen[MAX_HELP];      /* checks each helper has completed */
static volatile long g_bad_read, g_bad_write;
static int g_helpers = 1;
static __thread sigjmp_buf t_jb;
static __thread volatile int t_guard;

static void on_segv(int sig, siginfo_t *si, void *uc) {
    if (t_guard) siglongjmp(t_jb, 1);
    char msg[160];                              /* a fault outside a probe: say where, then stop */
    int n = snprintf(msg, sizeof msg, "tlb_unmap: unexpected signal %d at %p (rip %#llx) in thread %ld, area %p\n", sig, si->si_addr,
                     (unsigned long long)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP], (long)syscall(SYS_gettid), (void *)g_area);

    if (write(1, msg, n > 0 ? (size_t)n : 0) < 0) _exit(98);
    _exit(99);
}

static uint8_t round_value(long r) { return (uint8_t)((r & 0x7f) + 1); }

/* Reads (or writes) one byte of the area; returns 0 when it faulted. */
static int touch(volatile uint8_t *p, int write, uint8_t v, uint8_t *out) {
    t_guard = 1;
    if (sigsetjmp(t_jb, 1)) { t_guard = 0; return 0; }
    if (write) *p = v;
    else *out = *p;
    t_guard = 0;
    return 1;
}

static void *helper(void *arg) {
    long id = (long)arg, it = 0;

    while (!g_stop) {
        if (it++ & 1) getppid();
        long g1 = __atomic_load_n(&g_gen, __ATOMIC_ACQUIRE);
        int mode = g1 ? g1 >= PBASE : g_mode;
        volatile uint8_t *p = g_area + (it % PAGES) * 4096 + 64 * (id + 1);
        uint8_t x = 0;

        if (mode == 0) {
            int ok = touch(p, 0, 0, &x);
            long g2 = __atomic_load_n(&g_gen, __ATOMIC_ACQUIRE);

            if (ok && g1 == g2 && g1 > 0) {
                long r = (g1 - 1) / 2;
                if ((g1 & 1) && x != round_value(r)) g_bad_read++;                            /* mapped and filled */
                if (!(g1 & 1) && x != 0 && x != round_value(r + 1)) g_bad_read++;            /* fresh pages (the next fill may have begun) */
            }
        } else {
            int ok = touch(p, 1, (uint8_t)(it | 1), 0);
            long g2 = __atomic_load_n(&g_gen, __ATOMIC_ACQUIRE);

            if (ok && g1 == g2 && g1 >= PBASE && !((g1 - PBASE) & 1)) g_bad_write++;     /* read-only all along, and the write went through */
        }
        g_seen[id]++;
    }
    return 0;
}

static void wait_helpers(void) {                /* every helper completes two more checks */
    long want[MAX_HELP];

    for (int i = 0; i < g_helpers; i++) want[i] = g_seen[i] + 2;
    for (int i = 0; i < g_helpers; i++)
        while (g_seen[i] < want[i]) sched_yield();
}

static int cpus(void) {
    cpu_set_t s;

    CPU_ZERO(&s);
    return sched_getaffinity(0, sizeof(s), &s) ? 1 : CPU_COUNT(&s);
}

static long stat_of(const char *key) {          /* /proc/bklstat counter, -1 when absent */
    FILE *f = fopen("/proc/bklstat", "r");
    char line[128], k[64];
    long v, r = -1;

    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, "%63s %ld", k, &v) == 2 && !strcmp(k, key)) r = v;
    if (f) fclose(f);
    return r;
}

static void count(void) {                       /* shootdowns and IPIs per call, helpers spinning in user mode on the other CPUs */
    const int n = 200;
    long s0 = stat_of("tlb_shootdowns"), i0 = stat_of("tlb_ipis"), w0 = stat_of("tlb_wait_tsc");

    for (int r = 0; r < n; r++) {
        uint8_t *q = mmap(g_area, AREA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);

        for (int k = 0; k < PAGES; k++) q[k * 4096] = 1;
        munmap(q, AREA);
    }
    /* Mapped again before anything else runs: the helpers keep writing to the area, and the hole must not be handed to malloc (fopen). */
    uint8_t *q = mmap(g_area, AREA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);

    for (int k = 0; k < PAGES; k++) q[k * 4096] = 1;
    long s1 = stat_of("tlb_shootdowns"), i1 = stat_of("tlb_ipis"), w1 = stat_of("tlb_wait_tsc");
    long s2 = stat_of("tlb_shootdowns"), i2 = stat_of("tlb_ipis"), w2 = stat_of("tlb_wait_tsc");

    for (int r = 0; r < n; r++) {
        mprotect(q, AREA, PROT_READ);
        mprotect(q, AREA, PROT_READ | PROT_WRITE);
    }
    long s3 = stat_of("tlb_shootdowns"), i3 = stat_of("tlb_ipis"), w3 = stat_of("tlb_wait_tsc");

    printf("tlb_unmap: %d helpers: per mmap+munmap of %d touched pages %.2f shootdowns %.2f IPIs %.0f kTSC waiting for acks; per mprotect RO+RW pair %.2f shootdowns %.2f IPIs %.0f kTSC\n",
           g_helpers, PAGES, (s1 - s0) / (double)n, (i1 - i0) / (double)n, (w1 - w0) / 1000.0 / n,
           (s3 - s2) / (double)n, (i3 - i2) / (double)n, (w3 - w2) / 1000.0 / n);
}

int main(int argc, char **argv) {
    pthread_t th[MAX_HELP];
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_NODEFER | SA_SIGINFO;
    sigaction(SIGSEGV, &sa, 0);
    sigaction(SIGBUS, &sa, 0);
    g_helpers = cpus() - 1;
    if (g_helpers < 1) g_helpers = 1;
    if (g_helpers > MAX_HELP) g_helpers = MAX_HELP;
    g_area = mmap(0, AREA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(g_area != MAP_FAILED);
    if (g_area == MAP_FAILED) REPORT("tlb_unmap");
    for (long i = 0; i < g_helpers; i++) CHECK(pthread_create(&th[i], 0, helper, (void *)i) == 0);

    if (argc > 1 && !strcmp(argv[1], "count")) {
        g_mode = 1;                             /* helpers only write; gen 0: nothing is checked */
        count();
    } else {
        int mapped = 1;

        for (long r = 0; r < ROUNDS; r++) {     /* remap */
            memset(g_area, round_value(r), AREA);
            __atomic_store_n(&g_gen, 2 * r + 1, __ATOMIC_RELEASE);
            wait_helpers();
            __atomic_store_n(&g_gen, 0, __ATOMIC_RELEASE);          /* changing: not checked */
            CHECK(munmap(g_area, AREA) == 0);
            mapped = mmap(g_area, AREA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == g_area;
            if (!mapped) break;
            __atomic_store_n(&g_gen, 2 * r + 2, __ATOMIC_RELEASE);
            wait_helpers();
        }
        CHECK(mapped);
        __atomic_store_n(&g_gen, 0, __ATOMIC_RELEASE);
        g_mode = 1;
        int stable = 1;

        for (long r = 0; r < ROUNDS; r++) {     /* protect */
            __atomic_store_n(&g_gen, 0, __ATOMIC_RELEASE);
            CHECK(mprotect(g_area, AREA, PROT_READ | PROT_WRITE) == 0);
            __atomic_store_n(&g_gen, PBASE + 2 * r + 1, __ATOMIC_RELEASE);
            wait_helpers();
            CHECK(mprotect(g_area, AREA, PROT_READ) == 0);
            __atomic_store_n(&g_gen, PBASE + 2 * r + 2, __ATOMIC_RELEASE);
            static uint8_t snap[AREA];

            memcpy(snap, g_area, AREA);
            wait_helpers();
            if (memcmp(snap, g_area, AREA)) stable = 0;            /* a write after mprotect returned */
        }
        CHECK(stable);
        CHECK(g_bad_read == 0);
        CHECK(g_bad_write == 0);
        if (g_bad_read || g_bad_write) printf("tlb_unmap: %ld stale reads, %ld stale writes\n", g_bad_read, g_bad_write);
    }
    g_stop = 1;
    for (int i = 0; i < g_helpers; i++) pthread_join(th[i], 0);
    REPORT("tlb_unmap");
}
