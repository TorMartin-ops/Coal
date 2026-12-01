/* Threads sharing one address space under preemption: page faults on the same fresh pages, concurrent mmap/munmap/mprotect,
 * futex ping-pong with signals, SSE and x87 state across preemption and signal handlers, exec with other threads running.
 * Results are counted, never timed, so the output is the same on every run. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define PAGE 4096
#define NTHR 6

static char *self_path;

static void run_threads(void *(*fn)(void *), int n) {
    pthread_t t[16];
    long ids[16];

    int created[16] = { 0 };

    for (int i = 0; i < n; i++) {
        int rc;

        ids[i] = i;
        rc = pthread_create(&t[i], NULL, fn, (void *)ids[i]);
        created[i] = rc == 0;
        if (rc) printf("  pthread_create(%d) failed: %d\n", i, rc);
        CHECK(rc == 0);
    }
    for (int i = 0; i < n; i++) if (created[i]) CHECK(pthread_join(t[i], NULL) == 0);
}

/* ---- many threads write into the same fresh pages ----------------------------------------------------------------- */

#define FP_PAGES 64
static char *fp_area;
static volatile int fp_go;
static volatile long fp_bad;

static void *fp_worker(void *arg) {
    long id = (long)arg;

    while (!fp_go) sched_yield();
    for (int pg = 0; pg < FP_PAGES; pg++) {
        volatile uint64_t *w = (volatile uint64_t *)(fp_area + pg * PAGE);
        w[id * 8] = 0x1000 + (uint64_t)id * 1000 + (uint64_t)pg;       /* first touch of the page may race with the others */
    }
    return NULL;
}

static void fresh_pages(void) {
    for (int round = 0; round < 12; round++) {
        fp_area = mmap(0, FP_PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        fp_go = 0;
        pthread_t t[NTHR];
        for (long i = 0; i < NTHR; i++) pthread_create(&t[i], NULL, fp_worker, (void *)i);
        fp_go = 1;
        for (int i = 0; i < NTHR; i++) pthread_join(t[i], NULL);
        long bad = 0;
        for (int pg = 0; pg < FP_PAGES; pg++)
            for (long id = 0; id < NTHR; id++)
                if (((uint64_t *)(fp_area + pg * PAGE))[id * 8] != 0x1000 + (uint64_t)id * 1000 + (uint64_t)pg) bad++;
        fp_bad += bad;
        munmap(fp_area, FP_PAGES * PAGE);
    }
    CHECK(fp_bad == 0);
}

/* ---- mmap, touch, verify, munmap in every thread at once ----------------------------------------------------------- */

static volatile long mm_bad, mm_done;

static void *mm_worker(void *arg) {
    long id = (long)arg;

    for (int i = 0; i < 300; i++) {
        size_t pages = 1 + (size_t)((i + id) % 7);
        unsigned char *p = mmap(0, pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) { mm_bad++; continue; }
        for (size_t o = 0; o < pages * PAGE; o += 64)               /* fresh memory must read as zero */
            if (p[o]) mm_bad++;
        for (size_t o = 0; o < pages * PAGE; o += 64) p[o] = (unsigned char)(id * 31 + i + (long)o);
        if ((i & 7) == 0) sched_yield();
        for (size_t o = 0; o < pages * PAGE; o += 64)
            if (p[o] != (unsigned char)(id * 31 + i + (long)o)) mm_bad++;
        munmap(p, pages * PAGE);
        __atomic_fetch_add(&mm_done, 1, __ATOMIC_RELAXED);        /* six threads: a plain increment can lose updates when preempted */
    }
    return NULL;
}

static void map_unmap(void) {
    run_threads(mm_worker, NTHR);
    CHECK(mm_bad == 0);
    CHECK(mm_done == NTHR * 300);
}

/* ---- mprotect flips while others read and write ------------------------------------------------------------------- */

#define MP_PAGES 32
static unsigned char *mp_area;
static volatile int mp_stop;
static volatile long mp_bad;

static void *mp_worker(void *arg) {
    long id = (long)arg;
    uint64_t seq = 0;

    while (!mp_stop) {
        for (int pg = 0; pg < MP_PAGES; pg++) {
            volatile uint64_t *w = (volatile uint64_t *)(mp_area + pg * PAGE + id * 8);
            *w = ++seq;
            if (*w != seq) mp_bad++;
        }
    }
    return NULL;
}

static void protect_churn(void) {
    pthread_t t[3];

    mp_area = mmap(0, MP_PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(mp_area, 0, MP_PAGES * PAGE);
    mp_stop = 0;
    for (long i = 0; i < 3; i++) pthread_create(&t[i], NULL, mp_worker, (void *)i);
    for (int i = 0; i < 400; i++) {                                 /* rights that keep read and write, so the workers never fault */
        int prot = PROT_READ | PROT_WRITE | ((i & 1) ? PROT_EXEC : 0);
        size_t first = (size_t)(i % MP_PAGES), len = MP_PAGES - first < 4 ? MP_PAGES - first : 4;
        if (mprotect(mp_area + first * PAGE, len * PAGE, prot) != 0) mp_bad++;
        if ((i & 15) == 0) sched_yield();
    }
    mp_stop = 1;
    for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
    CHECK(mp_bad == 0);
    munmap(mp_area, MP_PAGES * PAGE);
}

/* ---- futex ping-pong while signals arrive ------------------------------------------------------------------------- */

static volatile uint32_t pp_turn;
static volatile long pp_signals;
#define PP_ROUNDS 3000

static long futex(volatile uint32_t *a, int op, uint32_t v) { return syscall(SYS_futex, a, op, v, NULL, NULL, 0); }

static void pp_handler(int s) { (void)s; pp_signals++; }

static void *pp_worker(void *arg) {
    uint32_t me = (uint32_t)(long)arg;

    for (int i = 0; i < PP_ROUNDS; i++) {
        uint32_t t;
        while ((t = __atomic_load_n(&pp_turn, __ATOMIC_ACQUIRE)) != me) futex(&pp_turn, 0 /* WAIT */, t);
        __atomic_store_n(&pp_turn, 1 - me, __ATOMIC_RELEASE);
        futex(&pp_turn, 1 /* WAKE */, 1);
    }
    return NULL;
}

static void futex_signals(void) {
    struct sigaction sa;
    pthread_t t[2];
    pid_t me = getpid();

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = pp_handler;
    sigaction(SIGUSR1, &sa, NULL);
    pp_turn = 0;
    for (long i = 0; i < 2; i++) pthread_create(&t[i], NULL, pp_worker, (void *)i);
    for (int i = 0; i < 40; i++) {
        syscall(SYS_tgkill, me, (pid_t)syscall(SYS_gettid), SIGUSR1);   /* to this thread: the workers must not lose wake-ups to it */
        kill(me, SIGUSR1);                                              /* to whichever thread takes it */
        sched_yield();
    }
    for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
    CHECK(pp_turn == 0);                                                  /* both made all their rounds: an even number of turns */
    CHECK(pp_signals >= 40);
}

/* ---- SSE and x87 registers survive preemption and signal handlers ---------------------------------------------------- */

static volatile int fpu_stop;
static volatile long fpu_bad, fpu_loops;

static void clobber_handler(int s) {
    (void)s;
    asm volatile("pxor %%xmm0, %%xmm0\n\tpxor %%xmm1, %%xmm1\n\tpxor %%xmm5, %%xmm5\n\tfldz\n\tfstp %%st(0)" ::: "xmm0", "xmm1", "xmm5", "st");
}

static void *fpu_worker(void *arg) {
    long id = (long)arg;
    uint64_t pat[4] __attribute__((aligned(16)));

    pat[0] = 0x1111111111111111ull * (uint64_t)(id + 1);
    pat[1] = 0xA5A5A5A5A5A5A5A5ull ^ (uint64_t)id;
    pat[2] = 0x0123456789ABCDEFull + (uint64_t)id;
    pat[3] = ~pat[2];
    while (!fpu_stop) {
        uint64_t out[6] __attribute__((aligned(16)));
        double x87;
        long spin = 20000;

        asm volatile("movdqa 0(%[p]), %%xmm0\n\tmovdqa 16(%[p]), %%xmm1\n\tmovdqa 0(%[p]), %%xmm5\n\t"
                     "fldl %[c]\n\t"
                     "1: dec %[n]\n\tjnz 1b\n\t"
                     "movdqa %%xmm0, 0(%[o])\n\tmovdqa %%xmm1, 16(%[o])\n\t"
                     "movdqa %%xmm5, 32(%[o])\n\t"
                     "fstpl %[x]"
                     : [n] "+r"(spin), [x] "=m"(x87)
                     : [p] "r"(pat), [o] "r"(out), [c] "m"(*(const double *)&pat[0])
                     : "xmm0", "xmm1", "xmm5", "st", "memory", "cc");
        if (out[0] != pat[0] || out[1] != pat[1] || out[2] != pat[2] || out[3] != pat[3] || out[4] != pat[0] || out[5] != pat[1] || x87 != *(double *)&pat[0]) fpu_bad++;
        fpu_loops++;
    }
    return NULL;
}

static void fpu_state(void) {
    struct sigaction sa;
    pthread_t t[4];

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = clobber_handler;
    sigaction(SIGUSR2, &sa, NULL);
    fpu_stop = 0;
    for (long i = 0; i < 4; i++) pthread_create(&t[i], NULL, fpu_worker, (void *)i);
    for (int i = 0; i < 60; i++) {
        for (int k = 0; k < 4; k++) pthread_kill(t[k], SIGUSR2);
        struct timespec ts = { 0, 2000000 };
        nanosleep(&ts, NULL);
    }
    fpu_stop = 1;
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    CHECK(fpu_bad == 0);
    CHECK(fpu_loops > 0);
}

/* ---- MAP_FIXED replacing a range while other threads map, fill and drop their own --------------------------------- */

static volatile long fx_bad;
static volatile int fx_stop;

static void *fx_owner(void *arg) {                          /* keeps a private page that must never change under it */
    long id = (long)arg;

    while (!fx_stop) {
        unsigned char *p = mmap(0, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) { fx_bad++; continue; }
        memset(p, (int)(0x40 + id), PAGE);
        for (int k = 0; k < 20; k++) {
            sched_yield();
            for (int o = 0; o < PAGE; o += 256) if (p[o] != 0x40 + id) fx_bad++;
        }
        munmap(p, PAGE);
    }
    return NULL;
}

static void fixed_replace(void) {
    pthread_t t[3];
    unsigned char *win = mmap(0, 8 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    fx_stop = 0;
    for (long i = 0; i < 3; i++) pthread_create(&t[i], NULL, fx_owner, (void *)i);
    for (int i = 0; i < 600; i++) {                          /* replaced memory is fresh zeroes, whatever was written before */
        memset(win, 0xEE, 8 * PAGE);
        if (mmap(win, 8 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != win) fx_bad++;
        for (int o = 0; o < 8 * PAGE; o += 512) if (win[o]) fx_bad++;
        if ((i & 7) == 0) sched_yield();
    }
    fx_stop = 1;
    for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
    CHECK(fx_bad == 0);
}

/* ---- mremap growing and moving, brk moving, madvise(DONTNEED) while others touch their own memory ----------------- */

static volatile long rm_bad;

static void *rm_worker(void *arg) {
    long id = (long)arg;

    for (int i = 0; i < 120; i++) {
        size_t n = 1 + (size_t)(i % 3);
        unsigned char *p = mmap(0, n * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        for (size_t o = 0; o < n * PAGE; o += 128) p[o] = (unsigned char)(id + (long)o);
        unsigned char *q = mremap(p, n * PAGE, (n + 3) * PAGE, MREMAP_MAYMOVE);   /* grows in place or moves with its pages */
        if (q == MAP_FAILED) { rm_bad++; continue; }
        for (size_t o = 0; o < n * PAGE; o += 128) if (q[o] != (unsigned char)(id + (long)o)) rm_bad++;
        for (size_t o = n * PAGE; o < (n + 3) * PAGE; o += 128) if (q[o]) rm_bad++;
        if (madvise(q, PAGE, MADV_DONTNEED) != 0 || q[0] != 0) rm_bad++;          /* dropped pages read back as zeroes */
        q = mremap(q, (n + 3) * PAGE, PAGE, 0);                                   /* shrinks */
        if (q == MAP_FAILED) { rm_bad++; continue; }
        sched_yield();
        munmap(q, PAGE);
    }
    return NULL;
}

static long brk_to(long to) { return syscall(SYS_brk, to); }       /* musl's sbrk refuses to move the break */

static void *brk_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < 200; i++) {
        long top = brk_to(0);
        if (brk_to(top + PAGE * 3) != top + PAGE * 3) { rm_bad++; continue; }
        ((volatile char *)top)[0] = 1;
        sched_yield();
        if (brk_to(top) != top) rm_bad++;
    }
    return NULL;
}

static void remap_brk_madvise(void) {
    pthread_t t[4];

    for (long i = 0; i < 3; i++) pthread_create(&t[i], NULL, rm_worker, (void *)i);
    pthread_create(&t[3], NULL, brk_worker, NULL);
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    CHECK(rm_bad == 0);
}

/* ---- fork while sibling threads write: the child's copy is a consistent snapshot, the parent's data is intact ------- */

static volatile int fk_stop;
static volatile long fk_bad;
static uint64_t fk_data[8 * 512];

static void *fk_writer(void *arg) {
    long id = (long)arg;
    uint64_t seq = 0;

    while (!fk_stop) {
        for (int pg = 0; pg < 8; pg++) {
            volatile uint64_t *w = &fk_data[pg * 512 + id * 8];
            *w = ++seq;
            if (*w != seq) fk_bad++;
        }
    }
    return NULL;
}

static void fork_siblings(void) {
    pthread_t t[3];

    fk_stop = 0;
    for (long i = 0; i < 3; i++) pthread_create(&t[i], NULL, fk_writer, (void *)i);
    for (int i = 0; i < 25; i++) {
        pid_t c = fork();
        if (c == 0) {                                          /* single thread here: its copy must hold still */
            uint64_t snap[3][8];
            for (int pg = 0; pg < 8; pg++) for (int id = 0; id < 3; id++) snap[id][pg] = fk_data[pg * 512 + id * 8];
            for (int k = 0; k < 50; k++) sched_yield();
            for (int pg = 0; pg < 8; pg++) for (int id = 0; id < 3; id++)
                if (snap[id][pg] != fk_data[pg * 512 + id * 8]) _exit(3);
            _exit(0);
        }
        int st = 0;
        waitpid(c, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) fk_bad++;
    }
    fk_stop = 1;
    for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
    CHECK(fk_bad == 0);
}

/* ---- execve while other threads of the process are running -------------------------------------------------------------- */

static void *spinner(void *arg) {
    (void)arg;
    for (;;) sched_yield();
    return NULL;
}

static void exec_with_threads(void) {
    for (int round = 0; round < 5; round++) {
        pid_t pid = fork();
        if (pid == 0) {
            pthread_t t[3];
            for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, spinner, NULL);
            sched_yield();
            execl(self_path, self_path, "exec-child", (char *)NULL);
            _exit(99);
        }
        int st = 0;
        CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 42);
    }
}

/* ---- many live threads, created by several threads at once --------------------------------------------------------- */

/* Every live thread owns a kernel stack in a window of virtual addresses that grows by a slot at a time; each 2 MiB crossed
 * needs a new page table, made by whichever creator gets there first. Creators running at once must all keep their stacks. */
#define SG_CREATORS 4
#define SG_PER 130
static volatile int sg_go, sg_up, sg_ran, sg_fail, sg_errno;
static int sg_pipe[2];

static void *sg_child(void *arg) {
    char c;

    (void)arg;
    __atomic_fetch_add(&sg_up, 1, __ATOMIC_ACQ_REL);
    if (read(sg_pipe[0], &c, 1) == 1) __atomic_fetch_add(&sg_ran, 1, __ATOMIC_ACQ_REL);
    return NULL;
}

static void *sg_creator(void *arg) {
    pthread_t t[SG_PER];
    int n = 0;

    (void)arg;
    while (!sg_go) sched_yield();
    for (int i = 0; i < SG_PER; i++)
    {
        int r = pthread_create(&t[n], NULL, sg_child, NULL);

        if (r == 0) n++;
        else { __atomic_fetch_add(&sg_fail, 1, __ATOMIC_ACQ_REL); sg_errno = r; }
    }
    for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
    return (void *)(long)n;
}

static void stack_growth(void) {
    pthread_t c[SG_CREATORS];
    long made = 0;

    CHECK(pipe(sg_pipe) == 0);
    sg_go = sg_up = sg_ran = sg_fail = sg_errno = 0;
    for (int i = 0; i < SG_CREATORS; i++) pthread_create(&c[i], NULL, sg_creator, NULL);
    sg_go = 1;
    while (sg_up < SG_CREATORS * SG_PER) {              /* all of them alive at the same time */
        struct timespec ts = { 0, 2000000 };
        nanosleep(&ts, NULL);
        static int idle;
        static int last;
        if (sg_up == last) { if (++idle > 3000) break; } else { idle = 0; last = sg_up; }
    }
    if (sg_up != SG_CREATORS * SG_PER) printf("thr_stress: stack_growth: %d threads up, %d pthread_create failures (last error %d)\n", sg_up, sg_fail, sg_errno);
    CHECK(sg_up == SG_CREATORS * SG_PER);
    for (int i = 0; i < SG_CREATORS * SG_PER; i++) CHECK(write(sg_pipe[1], "x", 1) == 1);
    for (int i = 0; i < SG_CREATORS; i++) { void *r; pthread_join(c[i], &r); made += (long)r; }
    CHECK(made == SG_CREATORS * SG_PER && sg_ran == made);
    close(sg_pipe[0]); close(sg_pipe[1]);
}

/* The kernel's stack window has a fixed number of slots, and every thread that ever lived must give its slot back for the
 * next. A free list of 128 entries dropped the rest: each burst of 520 threads used up 392 slots for good, and after about
 * 140 bursts clone failed with EAGAIN (then every fork and exec, agentd's included). /proc/meminfo reports how many slots the
 * window has needed so far: a burst that follows an earlier one of the same size must not raise it. */
#define KR_THREADS 520
static int kr_pipe[2];

static void *kr_child(void *arg) {
    char c;

    (void)arg;
    (void)!read(kr_pipe[0], &c, 1);
    return NULL;
}

static int kr_slots(void) {
    char buf[1024];
    int fd = open("/proc/meminfo", O_RDONLY), n, v = -1;
    char *p;

    if (fd < 0) return -1;
    n = (int)read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    p = strstr(buf, "KStackSlots:");
    if (p) v = atoi(p + 12);
    return v;
}

static int kr_burst(void) {
    static pthread_t t[KR_THREADS];
    pthread_attr_t at;
    int n = 0;

    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 32768);
    for (int i = 0; i < KR_THREADS; i++)
        if (pthread_create(&t[n], &at, kr_child, NULL) == 0) n++;
    for (int i = 0; i < n; i++) (void)!write(kr_pipe[1], "x", 1);
    for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
    return n;
}

static void kstack_recycle(void) {
    int first, last;

    CHECK(pipe(kr_pipe) == 0);
    CHECK(kr_burst() == KR_THREADS);
    first = kr_slots();
    for (int r = 0; r < 3; r++) CHECK(kr_burst() == KR_THREADS);
    last = kr_slots();
    printf("thr_stress: kstack_recycle: window slots in use at most %d after one burst, %d after four\n", first, last);
    CHECK(first > 0 && last > 0 && last <= first + 64);
    close(kr_pipe[0]); close(kr_pipe[1]);
}

int main(int argc, char **argv) {
    self_path = argv[0];
    if (argc > 1 && !strcmp(argv[1], "exec-child")) _exit(42);
    RUN(fresh_pages);
    RUN(map_unmap);
    RUN(protect_churn);
    RUN(futex_signals);
    RUN(fpu_state);
    RUN(fixed_replace);
    RUN(remap_brk_madvise);
    RUN(fork_siblings);
    RUN(stack_growth);
    RUN(kstack_recycle);
    RUN(exec_with_threads);
    REPORT("thr_stress");
}
