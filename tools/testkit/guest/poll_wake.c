/* A task that blocks in poll() while another task is in the middle of a wake-up must still be woken by the next one.
 *
 * drv_wake_queue() took a wait queue's list with two instructions (load the head, store NULL) with interrupts on. A clock event
 * between the two that ended the waker's time slice let a poller run, find nothing ready, put itself on the poll queue and block;
 * the waker then went on and stored NULL over it. The poller was on no queue any more and no later wake-up found it: poll() with
 * no timeout never returned although its descriptors had become ready (distro/cargo: cargo waited for ever on the pipes of a
 * rustc that had exited; the waker was the child's execve closing a close-on-exec unix socket).
 *
 * The waker here calls listen() on a unix socket in a loop: each call wakes "everybody in poll" (drv_wake_all) with interrupts
 * on and changes nothing else. The first call makes the poller runnable, so the waker's slice ends somewhere in the burst and the
 * poller, with nothing to read, blocks again. A delay before each burst, one instruction longer every round, moves the slice end
 * over every instruction of the loop, the two of the window included. After the burst a byte is written to the poller's pipe:
 * it must answer. Deterministic on one CPU under icount; with more CPUs it only checks that nothing is lost. */
#define _GNU_SOURCE
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define SPAN      4096          /* instructions the delay sweeps over: more than one listen() call takes, kernel and user */
#define SWEEPS    1
#define BURST_US  3500          /* longer than the longest time slice (3 ms), so every burst contains a slice end */
#define ANSWER_MS 2000

static long mono_us(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}

/* Exactly 2 * (n / 2) + (n & 1) instructions more for n than for 0. */
static void delay(unsigned long n) {
    unsigned long pairs = n / 2;

    if (n & 1) __asm__ volatile("nop");
    if (pairs) __asm__ volatile("1: dec %0; jnz 1b" : "+r"(pairs) : : "cc");
}

static void poller(int in, int ack) {
    struct pollfd p = { in, POLLIN, 0 };
    char c;

    for (;;) {
        if (poll(&p, 1, -1) != 1) _exit(2);
        if (read(in, &c, 1) != 1) _exit(0);                 /* the writer closed: done */
        if (write(ack, &c, 1) != 1) _exit(3);
    }
}

int main(int argc, char **argv) {
    int in[2], ack[2], s, lost = 0, late = 0;
    long rounds = (argc > 1 ? atol(argv[1]) : SWEEPS) * SPAN, r, calls = 0;
    struct sockaddr_un a = { AF_UNIX, "" };                 /* an abstract address: nothing to unlink */
    struct pollfd pa;
    unsigned burst;
    pid_t kid;
    long t0;
    char c = 'x';

    CHECK(pipe(in) == 0 && pipe(ack) == 0);
    CHECK((s = socket(AF_UNIX, SOCK_STREAM, 0)) >= 0);
    a.sun_path[1] = 'p'; a.sun_path[2] = 'w'; a.sun_path[3] = (char)('0' + getpid() % 10);
    CHECK(bind(s, (struct sockaddr *)&a, sizeof(sa_family_t) + 4) == 0);
    CHECK(listen(s, 1) == 0);
    kid = fork();
    CHECK(kid >= 0);
    if (kid == 0) { close(in[1]); close(ack[0]); poller(in[0], ack[1]); }
    close(in[0]);
    close(ack[1]);
    pa = (struct pollfd){ ack[0], POLLIN, 0 };

    t0 = mono_us();                                         /* listen() calls in BURST_US */
    for (int i = 0; i < 256; i++) listen(s, 1);
    t0 = mono_us() - t0;
    burst = (unsigned)(256L * BURST_US / (t0 > 0 ? t0 : 1)) + 1;
    if (burst > 100000) burst = 100000;

    for (r = 0; r < rounds && !lost; r++) {
        delay((unsigned long)(r % SPAN));
        for (unsigned i = 0; i < burst; i++) listen(s, 1);  /* wakes the poller; it finds nothing and blocks again */
        calls += burst;
        if (write(in[1], &c, 1) != 1) break;
        t0 = mono_us();
        if (poll(&pa, 1, ANSWER_MS) != 1) { lost = 1; break; }
        if (mono_us() - t0 > ANSWER_MS * 500L) late++;
        if (read(ack[0], &c, 1) != 1) break;
    }
    if (lost) printf("poll_wake: round %ld (delay %ld): the poller did not return from poll() within %d ms of a write to its pipe\n",
                     r, r % SPAN, ANSWER_MS);
    CHECK(!lost);
    CHECK(r == rounds);
    CHECK(late == 0);
    CHECK(calls > 0);
    kill(kid, SIGKILL);                                     /* a lost poller would never see the pipe close */
    waitpid(kid, 0, 0);
    REPORT("poll_wake");
}
