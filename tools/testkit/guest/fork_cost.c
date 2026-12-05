/* Cost of fork + exit + wait (1000 rounds). With the argument `time` it prints microseconds per fork (compare libc variants and CPU counts); without,
 * nothing that depends on guest time: icount runs are not instruction-exact between runs (a host-timed device event moves an interrupt), so a
 * printed timing differs in its last digits and would make the deterministic run a NONDETERMINISM. */
#include <stdint.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

static double now(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    (void)argv;
    enum { N = 1000 };
    double t0 = now();

    for (int i = 0; i < N; i++) {
        pid_t p = fork();

        if (p == 0) _exit(0);
        CHECK(p > 0 && waitpid(p, 0, 0) == p);
    }
    double dt = now() - t0;

    if (argc > 1) printf("fork_cost: %d forks in %.3f s: %.0f us per fork\n", N, dt, dt * 1e6 / N);
    if (argc > 1) {                             /* where the time goes at more than one CPU: BKL wait and IPIs over this run (the file counts since boot) */
        FILE *f = fopen("/proc/bklstat", "r");
        char line[128];

        while (f && fgets(line, sizeof line, f)) printf("fork_cost: bklstat %s", line);
        if (f) fclose(f);
    }
    CHECK(dt > 0);
    REPORT("fork_cost");
}
