/* Threads die with robust mutexes locked while their siblings make the mutexes' page change its frame: one forks all the time (the page
 * becomes copy-on-write, and the last child keeps the old frame) and one writes to it (the copy is broken). The kernel marks every mutex
 * of a dead owner (FUTEX_OWNER_DIED) in the page that the process sees: whoever locks one next gets EOWNERDEAD. A mark that went into the
 * old frame leaves the mutex locked by a thread that does not exist any more. glibc leaves the list to the kernel; musl walks it itself
 * for private mutexes, so its build only checks that nothing else goes wrong. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "check.h"

#define ROUNDS  400
#define MUTEXES 24

static struct page { pthread_mutex_t m[MUTEXES]; volatile long scratch[64]; } *g_page;
static volatile int g_stop, g_forks, g_forks_bad;

static void *owner(void *a) {
    (void)a;
    for (int i = 0; i < MUTEXES; i++) if (pthread_mutex_lock(&g_page->m[i])) return (void *)1;
    return 0;                                   /* dies with all of them */
}

static void *forker(void *a) {
    pid_t old = 0;

    (void)a;
    while (!g_stop || old) {
        int st, stop = g_stop;
        pid_t p = stop ? 0 : fork();

        if (!stop && !p) for (;;) pause();    /* until the next one is there */
        if (p < 0) { g_forks_bad++; p = 0; }
        if (old && (kill(old, SIGKILL) || waitpid(old, &st, 0) != old)) g_forks_bad++;
        old = p;
        g_forks++;
    }
    return 0;
}

static void *writer(void *a) {
    while (!g_stop) { g_page->scratch[(long)a]++; sched_yield(); }
    return 0;
}

static void owners_die(void) {
    pthread_mutexattr_t at;
    pthread_t f, w, o;
    int dead = 0, lost = 0, bad = 0;

    g_page = mmap(0, (sizeof *g_page + 4095) & ~4095ul, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pthread_mutexattr_init(&at);
    CHECK(!pthread_mutexattr_setrobust(&at, PTHREAD_MUTEX_ROBUST));
    for (int i = 0; i < MUTEXES; i++) CHECK(!pthread_mutex_init(&g_page->m[i], &at));
    CHECK(!pthread_create(&f, 0, forker, 0));
    CHECK(!pthread_create(&w, 0, writer, (void *)1));
    for (int r = 0; r < ROUNDS && !lost; r++) {
        void *rc;

        if (pthread_create(&o, 0, owner, 0) || pthread_join(o, &rc) || rc) { bad++; break; }
        for (int i = 0; i < MUTEXES; i++) {
            int e = pthread_mutex_trylock(&g_page->m[i]);

            if (e == EOWNERDEAD) { dead++; bad += pthread_mutex_consistent(&g_page->m[i]) != 0; bad += pthread_mutex_unlock(&g_page->m[i]) != 0; }
            else if (e == EBUSY) lost++;        /* its owner is gone, and nobody was told */
            else bad++;
        }
    }
    g_stop = 1;
    pthread_join(f, 0);
    pthread_join(w, 0);
    CHECK(lost == 0);
    CHECK(bad == 0);
    CHECK(dead == ROUNDS * MUTEXES);
    CHECK(g_forks > 0 && g_forks_bad == 0);
}

int main(void) {
    RUN(owners_die);
    REPORT("robust_stress");
}
