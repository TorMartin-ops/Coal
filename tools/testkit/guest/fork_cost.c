/* Cost of fork + exit + wait (1000 rounds), printed as microseconds per fork: compare libc variants and CPU counts. Only sanity-checked. */
#include <stdint.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

static double now(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

int main(void) {
    enum { N = 1000 };
    double t0 = now();

    for (int i = 0; i < N; i++) {
        pid_t p = fork();

        if (p == 0) _exit(0);
        CHECK(p > 0 && waitpid(p, 0, 0) == p);
    }
    double dt = now() - t0;

    printf("fork_cost: %d forks in %.3f s: %.0f us per fork\n", N, dt, dt * 1e6 / N);
    CHECK(dt > 0);
    REPORT("fork_cost");
}
