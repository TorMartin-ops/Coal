/* fork() gives the child the parent's memory as of one moment, as far as any thread's program order can tell: a thread that
 * writes A and then B never leaves a child that sees the new B with the old A. The page-table copy of fork lets other tasks run
 * every couple of milliseconds (dup_mm); a sibling that wrote a page the copy had already passed (breaking its copy-on-write)
 * and then a page the copy had not reached yet left exactly that: glibc's child then walked a list of thread stacks whose
 * links came from two moments, a cycle, and spun for good (futex_fork_glibc timed out). A big parent makes the copy long
 * enough to be interrupted; A sits in its first page and B in its last, so the copy reaches A first. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "check.h"

#define REGION (48L << 20)
#define FORKS  12

static volatile long *g_a, *g_b;
static volatile int g_stop;

static void *writer(void *arg) {
    (void)arg;
    for (long seq = 1; !g_stop; seq++) {
        *g_a = seq;                                     /* A first, then B: a child may see B behind A, never ahead */
        *g_b = seq;
    }
    return 0;
}

int main(void) {
    char *r = mmap(0, REGION, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pthread_t w;
    int torn = 0;

    CHECK(r != MAP_FAILED);
    if (r == MAP_FAILED) REPORT("fork_snapshot");
    for (long i = 0; i < REGION; i += 4096) r[i] = 1;   /* every page mapped: thousands of entries to copy */
    g_a = (volatile long *)r;
    g_b = (volatile long *)(r + REGION - 4096);
    CHECK(pthread_create(&w, 0, writer, 0) == 0);
    for (int i = 0; i < FORKS; i++) {
        pid_t p = fork();
        int st = 0;

        if (p == 0) _exit(*g_b > *g_a ? 1 : 0);        /* only the copy is read: nothing runs here that the test does not show */
        CHECK(p > 0 && waitpid(p, &st, 0) == p && WIFEXITED(st));
        if (WIFEXITED(st) && WEXITSTATUS(st)) torn++;
    }
    g_stop = 1;
    pthread_join(w, 0);
    if (torn) printf("fork_snapshot: %d of %d children saw B written after A without A\n", torn, FORKS);
    CHECK(torn == 0);
    REPORT("fork_snapshot");
}
