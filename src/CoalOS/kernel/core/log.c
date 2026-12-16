/**
 * @file log.c
 * @brief Kernel log: formats a message once and sends it to the screen, COM1
 *        and the ring buffer behind dmesg.
 */
#include <kernel/core/log.h>
#include <kernel/drivers/display/terminal.h>
#include <kernel/drivers/display/serial.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/sync/spinlock.h>
#include <kernel/cpu/percpu.h>
#include <libc/stdarg.h>

#define LINE_MAX_LEN 256

static char     g_ring[KLOG_RING_SIZE];
static uint32_t g_total;                 /* bytes ever written */
static uint32_t g_cleared;               /* value of g_total at the last clear */
/* The log lock is the id of the CPU that holds it (-1: free, -2: the boot CPU before per-CPU data), set by the one atomic
 * that takes it: an NMI that lands on the holder knows so at any instant, also right after the lock was taken (a spinlock
 * plus a separate owner field left a window there). It is a leaf lock: nothing is taken under it but the screen's and the
 * sink's, so it is not given to the lock checker, whose held list belongs to the big kernel lock's holder anyway. */
static volatile int g_owner = -1;

/* The CPU's index. Call with interrupts off: with them on the task may be on another CPU by the time the answer is used, and the
 * lock's owner would name a CPU that does not hold it (an NMI there would write through the lock, one on the real holder wait
 * for it forever). */
static int log_me(void) { return g_percpu_ready ? (int)this_cpu()->id : -2; }

/* Interrupts are off (the caller keeps the flags for log_unlock). */
static void log_take(int me) {
    int free_ = -1;

    while (!__atomic_compare_exchange_n(&g_owner, &free_, me, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        free_ = -1;
        asm volatile("pause" ::: "memory");
    }
}

static uintptr_t log_lock(void) {
    uintptr_t flags = local_irq_save();

    log_take(log_me());
    return flags;
}

static void log_unlock(uintptr_t flags) {
    __atomic_store_n(&g_owner, -1, __ATOMIC_RELEASE);
    local_irq_restore(flags);
}

static const char *const level_names[] = { "TRACE", "DEBUG", "INFO ", "WARN ", "ERROR", "FATAL" };

/* s must be NUL terminated at s[n]. */
static int _snprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

/* Once user space owns the console, only warnings and errors go to the screen
 * (like Linux's console loglevel); everything still reaches COM1 and dmesg. */
static bool g_console_quiet;
static void (*g_sink)(const char *s, size_t n);


void klog_set_sink(void (*sink)(const char *s, size_t n)) {
    g_sink = sink;
}

void klog_console_quiet(void) {
    g_console_quiet = true;
}

static void write_out(const char *s, size_t n, bool to_screen) {
    for (size_t i = 0; i < n; i++) g_ring[g_total++ % KLOG_RING_SIZE] = s[i];
    if (to_screen) terminal_write_bytes(s, n);
    serial_write(s);
    if (g_sink) g_sink(s, n);
}

static void emit(const char *s, size_t n, bool to_screen) {
    uintptr_t flags = local_irq_save();         /* before this CPU is named: the owner test and the lock are about the same CPU */
    int me = log_me();
    bool nmi = cpu_in_nmi();

    /* The NMI handler (the stall dump the test kit asks for) can land anywhere. On the CPU that holds the log lock waiting
     * would never end: write the ring and COM1 without the lock, the line may mix with the one it interrupted. The same for
     * a line logged from inside the writers (the screen or the sink reporting something): interrupts are off while the
     * lock is held, so nothing else finds its own CPU holding it. In an NMI never the screen or the sink: they take locks
     * of their own that this CPU may hold. On another CPU the NMI waits its turn for the log lock. */
    if (me >= 0 && __atomic_load_n(&g_owner, __ATOMIC_ACQUIRE) == me) {
        for (size_t i = 0; i < n; i++) g_ring[g_total++ % KLOG_RING_SIZE] = s[i];
        serial_write(s);
        local_irq_restore(flags);
        return;
    }
    log_take(me);

    if (nmi) {
        for (size_t i = 0; i < n; i++) g_ring[g_total++ % KLOG_RING_SIZE] = s[i];
        serial_write(s);
    } else {
        write_out(s, n, to_screen);
    }
    log_unlock(flags);
}

#ifdef COAL_DEBUG_KERNEL
void klog_locked_call(void (*fn)(void)) {
    uintptr_t flags = log_lock();

    fn();
    log_unlock(flags);
}
#endif

static void emit_va(char *buf, size_t used, bool to_screen, const char *fmt, va_list ap) {
    int n = _vsnprintf(buf + used, LINE_MAX_LEN - used - 2, fmt, ap);

    if (n < 0) return;
    used += (size_t)n;
    if (used == 0 || buf[used - 1] != '\n') buf[used++] = '\n';
    buf[used] = '\0';
    emit(buf, used, to_screen);
}

void klog(int level, const char *module, const char *fmt, ...) {
    char buf[LINE_MAX_LEN];
    va_list ap;
    size_t head;
    uint32_t ms = (uint32_t)timer_uptime_ms();
    const char *parts[] = { level_names[level], "] ", module, ": " };

    head = (size_t)_snprintf(buf, sizeof(buf) / 2, "[%5u.%03u] [", ms / 1000, ms % 1000);
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
        for (const char *p = parts[i]; *p && head < sizeof(buf) / 2; p++) buf[head++] = *p;

    va_start(ap, fmt);
    emit_va(buf, head, !g_console_quiet || level >= LVL_WARN, fmt, ap);
    va_end(ap);
}

void kprintf(const char *fmt, ...) {
    char buf[LINE_MAX_LEN];
    va_list ap;

    va_start(ap, fmt);
    emit_va(buf, 0, true, fmt, ap);
    va_end(ap);
}

size_t klog_ring_size(void) {
    uint32_t n = g_total - g_cleared;
    return n < KLOG_RING_SIZE ? n : KLOG_RING_SIZE;
}

size_t klog_ring_copy(char *buf, size_t len) {
    uintptr_t flags = log_lock();
    size_t n = klog_ring_size();

    if (len < n) n = len;
    for (size_t i = 0; i < n; i++) buf[i] = g_ring[(g_total - n + i) % KLOG_RING_SIZE];
    log_unlock(flags);
    return n;
}

void klog_ring_clear(void) {
    g_cleared = g_total;
}
