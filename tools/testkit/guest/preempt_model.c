/* The kernel's preemption model, shown from user mode: a task is switched out in the middle of a system call, and the task
 * that runs next executes kernel code of its own before the first one goes on.
 *
 * One thread makes a single long system call (sendfile of a 16 MiB file to /dev/null: one call that copies in the kernel for
 * many time slices and never gives up the CPU by itself). A second thread
 * makes short system calls (getpid) in a loop and counts them. On one CPU the counter can only move during the long call if
 * a clock event preempted the first thread inside the kernel AND the big kernel lock went with the CPU to the second thread,
 * whose system calls then ran while the first call was half done. So nothing a system call reads with interrupts on is
 * safe from other tasks until it has finished using it, big kernel lock or not: the fact behind the lost wake-up in
 * drivers/wait.c (poll_wake.c) and behind the race checker (docs/testing/racecheck.md).
 *
 * Deterministic on one CPU under icount. With more CPUs the second thread runs elsewhere and has to wait for the lock, which a
 * CPU that does not switch tasks keeps to the end of its system call: the count is printed, not checked. */
#define _FILE_OFFSET_BITS 64
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/sendfile.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "check.h"

#define LONG_COPY (16l << 20)

static volatile int g_stop;
static volatile long g_calls;

static void *caller(void *arg) {
    (void)arg;
    while (!g_stop) {
        syscall(SYS_getpid);
        __atomic_add_fetch(&g_calls, 1, __ATOMIC_SEQ_CST);
    }
    return 0;
}

int main(int argc, char **argv) {
    (void)argv;
    int in = open("/tmp/preempt_model.dat", O_RDWR | O_CREAT | O_TRUNC, 0600), out = open("/dev/null", O_WRONLY);
    long before, after, got, cpus = sysconf(_SC_NPROCESSORS_ONLN);
    pthread_t t;

    CHECK(in >= 0 && out >= 0);
    CHECK(ftruncate(in, LONG_COPY) == 0);                           /* a hole: reads as zeros */
    CHECK(pthread_create(&t, 0, caller, 0) == 0);
    while (__atomic_load_n(&g_calls, __ATOMIC_SEQ_CST) < 10) sched_yield();
    before = __atomic_load_n(&g_calls, __ATOMIC_SEQ_CST);
    got = sendfile(out, in, 0, LONG_COPY);                          /* one system call */
    after = __atomic_load_n(&g_calls, __ATOMIC_SEQ_CST);
    g_stop = 1;
    pthread_join(t, 0);
    unlink("/tmp/preempt_model.dat");
    CHECK(got == (long)LONG_COPY);
    if (argc > 1)                       /* the count depends on timing (disk completions): printed only on request */
        printf("preempt_model: %ld system calls of another thread ran during one sendfile() on %ld CPU%s\n", after - before,
               cpus, cpus == 1 ? "" : "s");
    if (cpus == 1) CHECK(after - before > 0);
    REPORT("preempt_model");
}
