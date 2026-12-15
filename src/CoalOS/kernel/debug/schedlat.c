/**
 * @file schedlat.c
 * @brief The longest stretch with interrupts off per boot (see schedlat.h). Debug kernel only.
 */
#include <kernel/debug/schedlat.h>
#include <kernel/debug/ksan.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/cpu/percpu.h>
#include <kernel/lib/string.h>
#include <kernel/drivers/display/terminal.h>
#include <libc/stdarg.h>

static int pf(char *buf, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int pf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;

    va_start(ap, fmt);
    int n = _vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

#define FRAMES 10

volatile int g_schedlat_on;
extern uint64_t g_mm_clone_windows, g_mm_clone_restarts;

static struct {
    uint64_t max_tsc, over10, over50, sections;
    uint32_t cpu, n;
    uintptr_t begin_ip, bt[FRAMES], begin_bt[FRAMES];
    uint32_t begin_n;
} g_lat;                                        /* updated with interrupts off; CPUs may race on a new maximum (debug numbers) */

static uint64_t g_off_since[MAX_CPUS];          /* TSC when this CPU turned interrupts off, 0: they are on (or unknown) */
static uintptr_t g_off_ip[MAX_CPUS], g_off_fp[MAX_CPUS], g_off_ret[MAX_CPUS];

static inline uint64_t tsc(void) {
    uint32_t lo, hi;

    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* Every interrupts-off transition comes here, several per system call: no backtrace (a frame walk per call made sec_test on
 * the debug kernel a sixth slower, past its time limit), only what lets the end walk the start's callers if the stretch is a
 * new maximum. The three hot paths skip UBSan's checks (the CPU index is below MAX_CPUS by construction): with them each
 * call was some 60 instructions. */
#define HOT __attribute__((no_sanitize("undefined")))

static uint64_t g_tsc_10ms, g_tsc_50ms;        /* 0 until the TSC rate is known */

HOT void schedlat_irqs_off(uintptr_t ip, uintptr_t fp) {
    uint32_t c = this_cpu()->id;

    g_off_since[c] = tsc();
    g_off_ip[c] = ip;
    g_off_fp[c] = fp;
    g_off_ret[c] = fp ? ((const uintptr_t *)fp)[1] : 0;       /* the frame's return address: proves at the end it is the same frame */
}

HOT void schedlat_irq_entry(void) {
    g_off_since[this_cpu()->id] = 0;
}

HOT void schedlat_irqs_on(void) {
    uint32_t c = this_cpu()->id;
    uint64_t t0 = g_off_since[c];

    if (!t0) return;
    g_off_since[c] = 0;
    uint64_t d = tsc() - t0;

    g_lat.sections++;
    if (d <= g_lat.max_tsc && d < g_tsc_10ms) return;
    if (!g_tsc_10ms) {
        uint64_t khz = clock_tsc_khz();

        g_tsc_10ms = khz * 10;
        g_tsc_50ms = khz * 50;
    }
    if (g_tsc_10ms && d >= g_tsc_10ms) g_lat.over10++;
    if (g_tsc_50ms && d >= g_tsc_50ms) g_lat.over50++;
    if (d <= g_lat.max_tsc) return;
    g_lat.max_tsc = d;
    g_lat.cpu = c;
    g_lat.begin_ip = g_off_ip[c];
    g_lat.begin_n = ksan_capture_from(g_off_fp[c], g_off_ret[c], g_lat.begin_bt, FRAMES);
    g_lat.n = ksan_capture(g_lat.bt, FRAMES);
}

size_t schedlat_format(char *out, size_t cap) {
    size_t len = 0;
    uint64_t khz = clock_tsc_khz();
    uintptr_t boff, bsize;
    const char *bname = ksym_lookup(g_lat.begin_ip, &boff, &bsize);
    int k = pf(out, cap, "max_us %lu cpu %u sections %lu over_10ms %lu over_50ms %lu\nfork_windows %lu fork_restarts %lu\nbegin %s+%#lx\n",
               (unsigned long)(khz ? g_lat.max_tsc * 1000 / khz : 0), (unsigned)g_lat.cpu, (unsigned long)g_lat.sections,
               (unsigned long)g_lat.over10, (unsigned long)g_lat.over50,
               (unsigned long)g_mm_clone_windows, (unsigned long)g_mm_clone_restarts, bname ? bname : "?", (unsigned long)boff);

    if (k > 0) len = (size_t)k < cap ? (size_t)k : cap - 1;
    for (uint32_t i = 0; i < g_lat.n && len + 1 < cap; i++) {
        uintptr_t off, size;
        const char *name = ksym_lookup(g_lat.bt[i], &off, &size);

        k = name ? pf(out + len, cap - len, "#%u %s+%#lx\n", (unsigned)i, name, (unsigned long)off)
                 : pf(out + len, cap - len, "#%u %#lx\n", (unsigned)i, (unsigned long)g_lat.bt[i]);
        if (k <= 0) break;
        len += (size_t)k < cap - len ? (size_t)k : cap - len - 1;
    }
    for (uint32_t i = 0; i < g_lat.begin_n && len + 1 < cap; i++) {
        uintptr_t off, size;
        const char *name = ksym_lookup(g_lat.begin_bt[i], &off, &size);

        k = name ? pf(out + len, cap - len, "begin#%u %s+%#lx\n", (unsigned)i, name, (unsigned long)off)
                 : pf(out + len, cap - len, "begin#%u %#lx\n", (unsigned)i, (unsigned long)g_lat.begin_bt[i]);
        if (k <= 0) break;
        len += (size_t)k < cap - len ? (size_t)k : cap - len - 1;
    }
    return len;
}
