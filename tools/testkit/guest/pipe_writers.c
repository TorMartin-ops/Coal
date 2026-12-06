/* Several writers on one pipe whose reader is slow: the pipe fills and the writers wait for room. A writer that waits must not
 * wake the other waiters when it has put nothing new in: two writers did exactly that, waking each other in turn without
 * leaving the kernel, and with the big kernel lock held across those switches the reader on another CPU never got in to drain
 * the pipe (kernel_test hung at --smp 2: two children writing their output, the shell reading it). Each writer's bytes must
 * arrive complete; 512-byte writes are atomic (PIPE_BUF), so every 512-byte record is one writer's. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define WRITERS 3
#define RECORDS 1500
#define REC     512

int main(void) {
    int fds[2];
    pid_t kid[WRITERS];
    long got[WRITERS] = { 0 };
    static unsigned char buf[4096], rec[REC];
    size_t have = 0;                                        /* bytes of the current record */
    int bad = 0;
    long reads = 0;

    CHECK(pipe(fds) == 0);
    for (int w = 0; w < WRITERS; w++) {
        kid[w] = fork();
        if (kid[w] == 0) {
            unsigned char out[REC];

            close(fds[0]);
            memset(out, 'A' + w, sizeof out);
            for (int i = 0; i < RECORDS; i++)
                if (write(fds[1], out, sizeof out) != (ssize_t)sizeof out) _exit(1);
            _exit(0);
        }
    }
    close(fds[1]);
    for (;;) {
        ssize_t n = read(fds[0], buf, sizeof buf);

        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            rec[have++] = buf[i];
            if (have == REC) {
                int w = rec[0] - 'A';

                if (w < 0 || w >= WRITERS || memcmp(rec, rec + 1, REC - 1)) bad++;
                else got[w] += REC;
                have = 0;
            }
        }
        if ((++reads & 15) == 0) {                          /* a slow reader: the pipe fills, the writers wait for room */
            struct timespec ts = { 0, 2000000 };
            nanosleep(&ts, 0);
        }
    }
    for (int w = 0; w < WRITERS; w++) {
        int st = 0;

        CHECK(waitpid(kid[w], &st, 0) == kid[w] && WIFEXITED(st) && WEXITSTATUS(st) == 0);
        CHECK(got[w] == (long)RECORDS * REC);
    }
    CHECK(have == 0);
    CHECK(bad == 0);
    REPORT("pipe_writers");
}
