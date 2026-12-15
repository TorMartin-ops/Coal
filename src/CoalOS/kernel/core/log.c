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
static spinlock_t g_lock;
static volatile int g_owner = -1;        /* the CPU holding g_lock in emit(), for an NMI that lands in the middle */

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
    int me = g_percpu_ready ? (int)this_cpu()->id : -2;

    /* The lock is held with interrupts off, so only an NMI (the test kit's inject-nmi, whose handler prints a stall
     * dump) can find its own CPU holding it: waiting would never end, and the debug kernel's lock checker halted the
     * CPU, after which every TLB shootdown waited for it and the guest hung. Write the ring and COM1 without the lock
     * (the line may mix with the one it interrupted); not the screen or the sink, which take locks of their own. */
    if (me >= 0 && __atomic_load_n(&g_owner, __ATOMIC_RELAXED) == me) {
        for (size_t i = 0; i < n; i++) g_ring[g_total++ % KLOG_RING_SIZE] = s[i];
        serial_write(s);
        return;
    }
    uintptr_t flags = spinlock_acquire_irqsave(&g_lock);

    g_owner = me;
    write_out(s, n, to_screen);
    g_owner = -1;
    spinlock_release_irqrestore(&g_lock, flags);
}

#ifdef COAL_DEBUG_KERNEL
void klog_locked_call(void (*fn)(void)) {
    uintptr_t flags = spinlock_acquire_irqsave(&g_lock);

    g_owner = g_percpu_ready ? (int)this_cpu()->id : -2;
    fn();
    g_owner = -1;
    spinlock_release_irqrestore(&g_lock, flags);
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
    uintptr_t flags = spinlock_acquire_irqsave(&g_lock);
    size_t n = klog_ring_size();

    g_owner = g_percpu_ready ? (int)this_cpu()->id : -2;      /* an NMI here logs without the lock, as in emit() */
    if (len < n) n = len;
    for (size_t i = 0; i < n; i++) buf[i] = g_ring[(g_total - n + i) % KLOG_RING_SIZE];
    g_owner = -1;
    spinlock_release_irqrestore(&g_lock, flags);
    return n;
}

void klog_ring_clear(void) {
    g_cleared = g_total;
}
