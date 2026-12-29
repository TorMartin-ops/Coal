/* Threads of one process attach, use and detach one System V segment. shmdt removes what is left of the attachment at its address and
 * nothing else: one that looked again after it had let the address space go removed the attachment a sibling had just got at that address. */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <sys/shm.h>
#include <unistd.h>
#include "check.h"

#define THREADS 4
#define ROUNDS  2000
#define PAGES   4

static int g_id, g_bad[THREADS];

static void fault(int sig) {
    static const char m[] = "FAIL: the attachment of another thread was unmapped\n";

    (void)sig;
    write(1, m, sizeof m - 1);
    _exit(1);
}

static void *user(void *a) {
    for (int i = 0; i < ROUNDS; i++) {
        volatile char *p = shmat(g_id, 0, 0);

        if (p == (char *)-1) { g_bad[(long)a]++; continue; }
        for (int k = 0; k < PAGES; k++) p[k * 4096 + (long)a] = 1;
        if (shmdt((void *)p)) g_bad[(long)a]++;
    }
    return 0;
}

static void attach_and_detach(void) {
    pthread_t t[THREADS];
    struct shmid_ds d;

    for (long i = 0; i < THREADS; i++) CHECK(!pthread_create(&t[i], 0, user, (void *)i));
    for (int i = 0; i < THREADS; i++) { CHECK(!pthread_join(t[i], 0)); CHECK(!g_bad[i]); }
    CHECK(!shmctl(g_id, IPC_STAT, &d) && d.shm_nattch == 0);
    CHECK(!shmctl(g_id, IPC_RMID, 0));
}

int main(void) {
    signal(SIGSEGV, fault);
    g_id = shmget(IPC_PRIVATE, PAGES * 4096, 0600);
    CHECK(g_id >= 0);
    RUN(attach_and_detach);
    REPORT("shm_detach");
}
