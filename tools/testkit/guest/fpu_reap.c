/* The FPU registers of a task survive the release of a dead task's FPU state on the same CPU.
 *
 * fpu_release() (kernel/process/fpu.c), called when a dead thread is freed, did `if (fpu_owner == p) fpu_owner = NULL` with
 * interrupts on. The idle loop frees dead threads, and a clock event that wakes a sleeper switches away from the idle loop
 * wherever it is (the kernel is preemptible wherever interrupts are on). Between the compare and the store the woken task
 * ran, took the FPU for itself (#NM: the registers are its own now, fpu_owner says so) and went back to sleep; the idle loop
 * then stored NULL over that. With no owner, the task's next FPU instruction loaded its saved area instead of keeping the
 * registers: every FPU and SSE register fell back to what it held the last time another task had taken the FPU.
 *
 * Here a child touches an SSE register (it becomes the owner), spins for `r` instructions and exits; the idle loop frees it.
 * The parent sleeps across that; its wake-up is a clock event at a fixed time, so `r` moves the idle loop's position at the
 * wake-up by one instruction a round. The parent then writes the round number to an SSE register, sleeps (the idle loop
 * finishes) and reads the register back. First the round is found at which the wake-up meets the child's exit (the child is
 * a zombie at the wake-up or not: a binary search), then the rounds before it sweep the wake-up over the instructions of the
 * free, two at a time. One CPU, deterministic under icount; with more CPUs the registers are saved at every switch and the test
 * only checks that they survive. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define SPAN   16384           /* instructions swept before the meeting point: the rest of the child's exit, the idle loop's way to the
                                * free (it may first finish zeroing a frame), the free. Seen: 2567 (glibc), 7019 (musl) */
#define STEP   2               /* the compare, the branch and the store give three places in a row: every second instruction meets one */
#define AFTER  64              /* and a few past it */
#define R_MAX  (1L << 22)

static void delay(unsigned long n) {                /* exactly 2 * (n / 2) + (n & 1) instructions more for n than for 0 */
    unsigned long pairs = n / 2;

    if (n & 1) __asm__ volatile("nop");
    if (pairs) __asm__ volatile("1: dec %0; jnz 1b" : "+r"(pairs) : : "cc");
}

static void sleep_ns(long ns) {
    struct timespec ts = { 0, ns };

    while (syscall(SYS_nanosleep, &ts, &ts) != 0 && errno == EINTR) { }
}

/* wait4 for a child whose exit sends no signal: Linux wants __WALL for it, Coal knows no such option. */
static long wait_kid(long kid, int nohang) {
    static int wall = __WALL;
    int status;
    long rc;

    for (;;) {
        rc = syscall(SYS_wait4, kid, &status, (nohang ? WNOHANG : 0) | wall, 0L);
        if (rc < 0 && errno == EINVAL && wall) { wall = 0; continue; }
        if (rc < 0 && errno == EINTR) continue;
        return rc;
    }
}

/* One round. Returns 1 if the child had exited when the parent woke, 0 if not, -1 if the register changed. */
static int one_round(long r, long sleep1_ns, unsigned long tag) {
    unsigned long back = 0, one = 1;
    long kid = syscall(SYS_clone, 0L, 0L, 0L, 0L, 0L);      /* a fork whose exit sends no signal: nothing but the clock wakes the parent */
    int gone;

    if (kid == 0) {
        __asm__ volatile("movq %0, %%xmm7" : : "r"(one) : "xmm7");      /* the child owns the FPU registers from here */
        delay((unsigned long)r);
        syscall(SYS_exit_group, 0);
    }
    if (kid < 0) return -2;
    sleep_ns(sleep1_ns);                                    /* the child runs and exits; the idle loop frees it; a clock event ends this */
    __asm__ volatile("movq %0, %%xmm6" : : "r"(tag) : "xmm6");          /* #NM: the registers are this task's now */
    gone = wait_kid(kid, 1) == kid;
    sleep_ns(1000000);                                      /* the idle loop runs again and finishes what it was doing */
    __asm__ volatile("movq %%xmm6, %0" : "=r"(back) : : "xmm6");
    if (!gone) wait_kid(kid, 0);
    return back != tag ? -1 : gone;
}

int main(int argc, char **argv) {
    long cpus = sysconf(_SC_NPROCESSORS_ONLN), sleep1 = 2000000, lo = 0, hi, rounds = 0, lost = 0, span = argc > 1 ? atol(argv[1]) : SPAN;
    unsigned long tag = 0x5eed0000;
    int rc;

    /* The sleep must outlast a child that does not spin at all. */
    while ((rc = one_round(0, sleep1, ++tag)) == 0 && sleep1 < 64000000) sleep1 *= 2;
    if (cpus == 1) CHECK(rc == 1);                           /* with more CPUs the host decides when the child's CPU runs: nothing to calibrate */
    if (rc < 0) lost++;
    for (hi = 1024; hi < R_MAX && (rc = one_round(hi, sleep1, ++tag)) == 1; hi *= 2) lo = hi;      /* a spin the sleep does not outlast */
    if (rc < 0) lost++;
    if (cpus == 1) CHECK(hi < R_MAX);                        /* elsewhere the child spins on another CPU, as fast as the clock */
    else if (hi >= R_MAX) lo = hi = 1024;
    while (hi - lo > 1 && !lost) {                           /* lo: gone at the wake-up, hi: not yet */
        long mid = lo + (hi - lo) / 2;

        rc = one_round(mid, sleep1, ++tag);
        if (rc < 0) lost++;
        else if (rc == 1) lo = mid;
        else hi = mid;
    }
    if (cpus == 1) {                                         /* the sweep: the wake-up from SPAN instructions after the exit down to before it */
        for (long r = lo > span ? lo - span : 0; r <= lo + AFTER && !lost; r += STEP, rounds++)
            if (one_round(r, sleep1, ++tag) < 0) {
                lost++;
                printf("fpu_reap: spin %ld (the exit meets the wake-up at %ld): an SSE register lost its value across a sleep\n", r, lo);
            }
    } else {
        for (int i = 0; i < 64 && !lost; i++, rounds++)
            if (one_round(lo > 64 ? lo - 64 + i : i, sleep1, ++tag) < 0) lost++;
    }
    CHECK(!lost);
    CHECK(rounds > 0);
    REPORT("fpu_reap");
}
