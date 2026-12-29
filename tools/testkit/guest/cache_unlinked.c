/* Threads whose last mapping of a file without a name goes at the same moment: a removed System V segment, an unlinked file, and one
 * that a sibling writes to through its descriptor. The kernel closes the page cache's own files of such a file at once, and whoever
 * does it must be alone: a second one used the cache after it was freed (kernel panic with 2 CPUs). All space must be back at the end. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/statfs.h>
#include <unistd.h>
#include "check.h"

#define THREADS 4
#define ROUNDS  1500
#define SIZE    16384

static int g_bad[THREADS], g_fd;
static volatile int g_stop;

static unsigned long free_blocks(void) {
    struct statfs s;
    return statfs("/dev/shm", &s) ? 0 : s.f_bfree;
}

static void *segments(void *a) {
    for (int i = 0; i < ROUNDS; i++) {
        int k = shmget(IPC_PRIVATE, SIZE, 0600);
        char *p = shmat(k, 0, 0);

        if (p == (char *)-1) { g_bad[(long)a]++; continue; }
        p[0] = 1;
        if (shmctl(k, IPC_RMID, 0) || shmdt(p)) g_bad[(long)a]++;
    }
    return 0;
}

static void *files(void *a) {
    char name[40];

    snprintf(name, sizeof name, "/dev/shm/cache_unlinked%ld", (long)a);
    for (int i = 0; i < ROUNDS; i++) {
        int fd = open(name, O_CREAT | O_RDWR, 0600);
        char *p = fd < 0 || ftruncate(fd, SIZE) ? MAP_FAILED : mmap(0, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

        if (close(fd) || unlink(name)) g_bad[(long)a]++;
        if (p == MAP_FAILED) { g_bad[(long)a]++; continue; }
        p[0] = 1;
        if (munmap(p, SIZE)) g_bad[(long)a]++;
    }
    return 0;
}

static void *writer(void *a) {
    char b[64] = { 1 };

    while (!g_stop) if (pwrite(g_fd, b, sizeof b, 0) != sizeof b) g_bad[(long)a]++;
    return 0;
}

static void *mapper(void *a) {
    for (int i = 0; i < 3 * ROUNDS; i++) {
        volatile char *p = mmap(0, SIZE, PROT_READ, MAP_SHARED, g_fd, 0);

        if (p == MAP_FAILED) { g_bad[(long)a]++; continue; }
        if (p[0] != 1) g_bad[(long)a]++;
        if (munmap((void *)p, SIZE)) g_bad[(long)a]++;
    }
    return 0;
}

static void together(void *(*f)(void *)) {
    pthread_t t[THREADS];

    for (long i = 0; i < THREADS; i++) CHECK(!pthread_create(&t[i], 0, f, (void *)i));
    for (int i = 0; i < THREADS; i++) { CHECK(!pthread_join(t[i], 0)); CHECK(!g_bad[i]); g_bad[i] = 0; }
}

static void removed_segments(void) { together(segments); }
static void unlinked_files(void) { together(files); }

static void written_meanwhile(void) {
    pthread_t w, m[2];

    g_fd = open("/dev/shm/cache_unlinked", O_CREAT | O_RDWR, 0600);
    CHECK(g_fd >= 0 && !ftruncate(g_fd, SIZE) && pwrite(g_fd, "\1", 1, 0) == 1 && !unlink("/dev/shm/cache_unlinked"));
    CHECK(!pthread_create(&w, 0, writer, 0));
    for (long i = 0; i < 2; i++) CHECK(!pthread_create(&m[i], 0, mapper, (void *)(i + 1)));
    for (int i = 0; i < 2; i++) CHECK(!pthread_join(m[i], 0));
    g_stop = 1;
    CHECK(!pthread_join(w, 0));
    CHECK(!g_bad[0] && !g_bad[1] && !g_bad[2]);
    close(g_fd);
}

int main(void) {
    unsigned long before = free_blocks();

    RUN(removed_segments);
    RUN(unlinked_files);
    RUN(written_meanwhile);
    CHECK(before && free_blocks() == before);
    REPORT("cache_unlinked");
}
