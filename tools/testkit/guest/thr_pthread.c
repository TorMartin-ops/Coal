/* pthread behaviour: locks, condition variables, barriers, TLS, cancellation, signals, robust mutexes, fork. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static long counter;

static void *count_up(void *arg) {
    for (int i = 0; i < 2000; i++) { pthread_mutex_lock(&mu); counter++; pthread_mutex_unlock(&mu); if (i % 64 == 0) sched_yield(); }
    return arg;
}

static void test_mutex(void) {
    pthread_t t[4];
    for (long i = 0; i < 4; i++) CHECK(pthread_create(&t[i], 0, count_up, (void *)i) == 0);
    for (long i = 0; i < 4; i++) { void *r; CHECK(pthread_join(t[i], &r) == 0 && r == (void *)i); }
    CHECK(counter == 8000);
}

static int queue[16], qn, done;

static void *producer(void *arg) {
    (void)arg;
    for (int i = 1; i <= 100; i++) {
        pthread_mutex_lock(&mu);
        while (qn == 16) pthread_cond_wait(&cv, &mu);
        queue[qn++] = i;
        pthread_cond_broadcast(&cv);
        pthread_mutex_unlock(&mu);
    }
    pthread_mutex_lock(&mu); done = 1; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
    return 0;
}

static void *consumer(void *arg) {
    long sum = 0;
    pthread_mutex_lock(&mu);
    while (!done || qn) {
        if (!qn) { pthread_cond_wait(&cv, &mu); continue; }
        sum += queue[--qn];
        pthread_cond_broadcast(&cv);
    }
    pthread_mutex_unlock(&mu);
    *(long *)arg = sum;
    return 0;
}

static void test_condvar(void) {
    pthread_t p, c;
    long sum = 0;
    counter = 0;
    pthread_create(&c, 0, consumer, &sum);
    pthread_create(&p, 0, producer, 0);
    pthread_join(p, 0);
    pthread_join(c, 0);
    CHECK(sum == 5050);

    struct timespec ts;                                 /* a timed wait nobody signals */
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 30000000;
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    pthread_mutex_lock(&mu);
    CHECK(pthread_cond_timedwait(&cv, &mu, &ts) == ETIMEDOUT);
    pthread_mutex_unlock(&mu);
}

static pthread_barrier_t bar;
static int serial_seen;

static void *barrier_thread(void *arg) {
    (void)arg;
    for (int round = 0; round < 3; round++)
        if (pthread_barrier_wait(&bar) == PTHREAD_BARRIER_SERIAL_THREAD) __atomic_add_fetch(&serial_seen, 1, __ATOMIC_SEQ_CST);
    return 0;
}

static void test_barrier(void) {
    pthread_t t[4];
    pthread_barrier_init(&bar, 0, 4);
    for (int i = 0; i < 4; i++) pthread_create(&t[i], 0, barrier_thread, 0);
    for (int i = 0; i < 4; i++) pthread_join(t[i], 0);
    CHECK(serial_seen == 3);
}

static __thread int tls_value = 7;
static __thread char tls_buf[300];

static void *tls_thread(void *arg) {
    long id = (long)arg;
    CHECK(tls_value == 7);
    tls_value = (int)id;
    memset(tls_buf, (int)id, sizeof(tls_buf));
    errno = (int)id;
    sched_yield();
    long ok = tls_value == id && tls_buf[299] == (char)id && errno == (int)id;
    return (void *)ok;
}

static void test_tls(void) {
    pthread_t t[8];
    tls_value = 99;
    errno = 123;
    for (long i = 0; i < 8; i++) pthread_create(&t[i], 0, tls_thread, (void *)(i + 1));
    for (int i = 0; i < 8; i++) { void *r; pthread_join(t[i], &r); CHECK(r == (void *)1); }
    CHECK(tls_value == 99 && errno == 123);
}

static void *id_thread(void *arg) { return (void *)((long)arg * 3 + 1); }

static void test_many(void) {
    pthread_t t[64];
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 128 * 1024);
    int created = 0;
    for (long i = 0; i < 64; i++) created += pthread_create(&t[i], &a, id_thread, (void *)i) == 0;
    CHECK(created == 64);
    int good = 0;
    for (long i = 0; i < 64; i++) { void *r; pthread_join(t[i], &r); good += r == (void *)(i * 3 + 1); }
    CHECK(good == 64);
}

static int cleanup_ran, in_loop;

static void on_cancel(void *arg) { (void)arg; cleanup_ran = 1; }

static void *cancel_thread(void *arg) {
    (void)arg;
    pthread_cleanup_push(on_cancel, 0);
    __atomic_store_n(&in_loop, 1, __ATOMIC_SEQ_CST);
    for (;;) { struct timespec ts = { 0, 5000000 }; nanosleep(&ts, 0); pthread_testcancel(); }
    pthread_cleanup_pop(0);
    return 0;
}

static void test_cancel(void) {
    pthread_t t;
    void *r = 0;
    pthread_create(&t, 0, cancel_thread, 0);
    while (!__atomic_load_n(&in_loop, __ATOMIC_SEQ_CST)) sched_yield();
    CHECK(pthread_cancel(t) == 0);
    CHECK(pthread_join(t, &r) == 0 && r == PTHREAD_CANCELED && cleanup_ran);
}

static int detached_done;

static void *detached_thread(void *arg) { (void)arg; __atomic_store_n(&detached_done, 1, __ATOMIC_SEQ_CST); return 0; }

static void test_detached(void) {
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    CHECK(pthread_create(&t, &a, detached_thread, 0) == 0);
    for (int i = 0; i < 1000 && !__atomic_load_n(&detached_done, __ATOMIC_SEQ_CST); i++) usleep(2000);
    CHECK(detached_done == 1);
}

static pthread_t handler_thread;
static volatile int handler_hits;

static void on_usr1(int sig) { (void)sig; handler_thread = pthread_self(); handler_hits++; }

static int ready;

static void *sig_thread(void *arg) {
    (void)arg;
    __atomic_store_n(&ready, 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < 2000 && handler_hits == 0; i++) usleep(1000);       /* interrupted by the signal */
    return 0;
}

static void test_signals(void) {
    struct sigaction sa = { .sa_handler = on_usr1 };
    sigaction(SIGUSR1, &sa, 0);
    pthread_t t;
    pthread_create(&t, 0, sig_thread, 0);
    while (!__atomic_load_n(&ready, __ATOMIC_SEQ_CST)) sched_yield();
    usleep(5000);
    CHECK(pthread_kill(t, SIGUSR1) == 0);
    pthread_join(t, 0);
    CHECK(handler_hits == 1 && pthread_equal(handler_thread, t));

    sigset_t block, old;                                /* a process-directed signal goes to a thread that accepts it */
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    handler_hits = 0;
    ready = 0;
    pthread_t u;
    pthread_create(&u, 0, sig_thread, 0);               /* inherits the blocked mask */
    pthread_join(u, 0);
    ready = 0;
    CHECK(kill(getpid(), SIGUSR1) == 0);
    sigset_t pend;
    sigpending(&pend);
    CHECK(sigismember(&pend, SIGUSR1) == 1);
    int got = 0;
    CHECK(sigwait(&block, &got) == 0 && got == SIGUSR1);
    pthread_sigmask(SIG_SETMASK, &old, 0);
    CHECK(pthread_kill(pthread_self(), 0) == 0);
}

static pthread_mutex_t robust_mu;

static void *robust_owner(void *arg) { (void)arg; pthread_mutex_lock(&robust_mu); return 0; }       /* exits holding it */

static void test_robust(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&robust_mu, &a);
    pthread_t t;
    pthread_create(&t, 0, robust_owner, 0);
    pthread_join(t, 0);
    int rc = pthread_mutex_lock(&robust_mu);
    CHECK(rc == EOWNERDEAD);
    CHECK(pthread_mutex_consistent(&robust_mu) == 0);
    CHECK(pthread_mutex_unlock(&robust_mu) == 0);
    CHECK(pthread_mutex_lock(&robust_mu) == 0);
    pthread_mutex_unlock(&robust_mu);
}

static void *fork_thread(void *arg) {
    (void)arg;
    pid_t pid = fork();
    if (pid == 0) _exit(5);
    int st = 0;
    return (void *)(long)(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 5);
}

static void test_fork(void) {
    pthread_t t;
    void *r = 0;
    pthread_create(&t, 0, fork_thread, 0);
    pthread_join(t, &r);
    CHECK(r == (void *)1);
}

static pthread_rwlock_t rw = PTHREAD_RWLOCK_INITIALIZER;
static sem_t sem;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static int once_n;

static void once_fn(void) { once_n++; }

static void *misc_thread(void *arg) {
    (void)arg;
    pthread_once(&once, once_fn);
    pthread_rwlock_rdlock(&rw);
    pthread_rwlock_unlock(&rw);
    sem_post(&sem);
    return 0;
}

static void test_misc(void) {
    pthread_t t[4];
    sem_init(&sem, 0, 0);
    pthread_rwlock_wrlock(&rw);
    for (int i = 0; i < 4; i++) pthread_create(&t[i], 0, misc_thread, 0);
    usleep(5000);
    pthread_rwlock_unlock(&rw);
    for (int i = 0; i < 4; i++) sem_wait(&sem);
    for (int i = 0; i < 4; i++) pthread_join(t[i], 0);
    CHECK(once_n == 1);

    cpu_set_t set;
    CHECK(sched_getaffinity(0, sizeof(set), &set) == 0 && CPU_COUNT(&set) >= 1);
    CHECK(syscall(SYS_gettid) == getpid());             /* the main thread's tid is the pid */
}

static pid_t tid_seen;

static void *tid_thread(void *arg) { (void)arg; tid_seen = (pid_t)syscall(SYS_gettid); return (void *)(long)getpid(); }

static void test_ids(void) {
    pthread_t t;
    void *pid;
    pthread_create(&t, 0, tid_thread, 0);
    pthread_join(t, &pid);
    CHECK((pid_t)(long)pid == getpid() && tid_seen != getpid() && tid_seen > 0);
}

int main(void) {
    RUN(test_mutex);
    RUN(test_condvar);
    RUN(test_barrier);
    RUN(test_tls);
    RUN(test_many);
    RUN(test_cancel);
    RUN(test_detached);
    RUN(test_signals);
    RUN(test_robust);
    RUN(test_fork);
    RUN(test_misc);
    RUN(test_ids);
    REPORT("thr_pthread");
}
