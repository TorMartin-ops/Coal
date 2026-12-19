/**
 * @file pit.c
 * @brief The clock (TSC, calibrated against PIT channel 0) and the PIT as a clock event device.
 */
#include <kernel/drivers/timer/pit.h>
#include <kernel/drivers/timer/clock.h>
#include <kernel/drivers/pic.h>
#include <kernel/cpu/idt.h>
#include <kernel/lib/div64.h>
#include <kernel/lib/port_io.h>
#include <kernel/lib/string.h>

#define PIT_BASE_HZ  1193182u
#define PIT_CH0      0x40
#define PIT_CMD      0x43
#define PIT_CMD_CH0_RATE_GEN 0x34 /* channel 0, lobyte/hibyte, mode 2 */
#define PIT_CMD_CH0_ONESHOT  0x30 /* channel 0, lobyte/hibyte, mode 0 */
#define PIT_CMD_CH0_LATCH    0x00 /* latch channel 0's current count */
#define CALIBRATE_MS 4u
#define PIT_COUNT_MULT 5003u /* counts = ns * 5003 >> 22, i.e. ns * 1.19318e-3 */
#define PIT_ONESHOT_MAX_NS   54000000u  /* 16-bit counter: 54.9 ms */

static uint32_t s_tsc_khz;              /* 0: no TSC, the clock counts PIT ticks */
static uint64_t s_tsc0;
static const char *s_tsc_source = "pit";
static volatile uint32_t s_pit_ticks;   /* only counted in periodic mode */

static uint16_t pit0_count(void) {
    outb(PIT_CMD, PIT_CMD_CH0_LATCH);
    uint8_t lo = inb(PIT_CH0);
    return (uint16_t)(lo | inb(PIT_CH0) << 8);
}

/* Channel 0 counts down from 0xFFFF (54 ms) without its output being used; returns the TSC rate in kHz over
 * CALIBRATE_MS of PIT time, and the TSC at the start in *t0. */
static uint32_t pit_calibrate(uint64_t *t0) {
    uint32_t want = PIT_BASE_HZ / 1000 * CALIBRATE_MS;

    outb(PIT_CMD, PIT_CMD_CH0_ONESHOT);
    outb(PIT_CH0, 0xFF);
    outb(PIT_CH0, 0xFF);
    uint16_t start = pit0_count(), now;
    *t0 = tsc_read();
    while ((uint16_t)(start - (now = pit0_count())) < want) { }
    uint64_t tsc = tsc_read() - *t0;
    return (uint32_t)(tsc * PIT_BASE_HZ / ((uint16_t)(start - now) * 1000ull));
}

static void cpuid4(uint32_t leaf, uint32_t r[4]) {
    asm volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(0));
}

/* The TSC rate a hypervisor states: CPUID 0x40000010 (VMware; KVM when QEMU knows the rate, e.g. -cpu host,+invtsc)
 * or Hyper-V's frequency MSR. 0 when there is none; *hv is set when the CPU runs under a hypervisor other than
 * QEMU's TCG (whose PIT and TSC both follow the instruction count, so one calibration is exact). */
static uint32_t hypervisor_tsc_khz(bool *hv) {
    uint32_t r[4], max;
    char sig[13];

    *hv = false;
    cpuid4(1, r);
    if (!(r[2] & (1u << 31))) return 0;                     /* CPUID.1:ECX bit 31: running under a hypervisor */
    cpuid4(0x40000000u, r);
    max = r[0];
    memcpy(sig, &r[1], 4);
    memcpy(sig + 4, &r[2], 4);
    memcpy(sig + 8, &r[3], 4);
    sig[12] = 0;
    *hv = strcmp(sig, "TCGTCGTCGTCG") != 0;
    if (max >= 0x40000010u && max < 0x40000100u) {
        cpuid4(0x40000010u, r);
        if (r[0] >= 100000u && r[0] < 100000000u) return r[0];
    }
    if (strcmp(sig, "Microsoft Hv") == 0 && max >= 0x40000003u) {
        cpuid4(0x40000003u, r);
        if (r[0] & (1u << 11)) {                            /* AccessFrequencyMsrs */
            uint32_t lo, hi;
            asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x40000022u));      /* HV_X64_MSR_TSC_FREQUENCY, Hz */
            uint64_t khz = (((uint64_t)hi << 32) | lo) / 1000;
            if (khz >= 100000u && khz < 100000000u) return (uint32_t)khz;
        }
    }
    return 0;
}

void timer_early_init(void) {
    uint32_t edx, khz;
    bool hv;

    asm volatile("cpuid" : "=d"(edx) : "a"(1) : "ebx", "ecx");
    if (!(edx & (1u << 4))) return;                         /* CPUID.1:EDX bit 4: TSC */

    s_tsc_khz = pit_calibrate(&s_tsc0);
    if ((khz = hypervisor_tsc_khz(&hv))) {
        s_tsc_source = "hypervisor";
        s_tsc_khz = khz;
    } else if (hv) {                                        /* a vCPU can be descheduled inside one run: median of three */
        uint64_t t;
        uint32_t a = s_tsc_khz, b = pit_calibrate(&t), c = pit_calibrate(&t);
        s_tsc_khz = a > b ? (b > c ? b : (a > c ? c : a)) : (a > c ? a : (b > c ? c : b));
        s_tsc_source = "pit x3";
    }
    clock_calibrate();
}

const char *timer_tsc_source(void) {
    return s_tsc_source;
}

uint32_t timer_tsc_khz(uint64_t *tsc0) {
    *tsc0 = s_tsc0;
    return s_tsc_khz;
}

uint32_t clock_tsc_khz(void) {
    return s_tsc_khz;
}

uint64_t pit_tick_ns(void) {
    return (uint64_t)s_pit_ticks * 1000000u;
}

/* One clock for the kernel and the vDSO: the TSC scaled in clock.c. */
uint64_t clock_ns(void) {
    return clock_monotonic_ns();
}

uint64_t timer_ticks(void) {
    return div64_32(clock_ns(), 1000000);
}

uint64_t timer_uptime_ms(void) {
    return timer_ticks();
}

/* ---- clock event device -------------------------------------------------------------- */

static void pit_arm(uint32_t delta_ns) {
    uint32_t count = (uint32_t)(((uint64_t)delta_ns * PIT_COUNT_MULT) >> 22) + 1;

    outb(PIT_CMD, PIT_CMD_CH0_ONESHOT);
    outb(PIT_CH0, (uint8_t)count);
    outb(PIT_CH0, (uint8_t)(count >> 8));
}

/* Channel 0 is still counting down the 54 ms of the calibration, or what the firmware left: an emulated PIT keeps a timer
 * for the moment its output changes. A one-shot of one count ends at once and leaves nothing behind. Not for a PIT that
 * is the clock event device. */
void pit_park(void) {
    outb(PIT_CMD, PIT_CMD_CH0_ONESHOT);
    outb(PIT_CH0, 1);
    outb(PIT_CH0, 0);
}

static void pit_ack(void) {
    if (!s_tsc_khz) s_pit_ticks++;      /* periodic mode: the interrupt is the clock */
    pic_send_eoi(0);
}

static void pit_irq(isr_frame_t *frame) {
    (void)frame;
    pit_ack();
    timer_interrupt();
}

static const struct clockevent pit_oneshot = { "pit", PIT_ONESHOT_MAX_NS, pit_arm, NULL };
static const struct clockevent pit_periodic = { "pit-periodic", 0, NULL, NULL };

const struct clockevent *pit_clockevent_init(void) {
    const uint16_t divisor = (uint16_t)(PIT_BASE_HZ / 1000);

    register_int_handler(IRQ0_VECTOR, pit_irq, NULL);
    pic_unmask(0);
    if (s_tsc_khz) return &pit_oneshot;
    outb(PIT_CMD, PIT_CMD_CH0_RATE_GEN);
    outb(PIT_CH0, (uint8_t)(divisor & 0xFF));
    outb(PIT_CH0, (uint8_t)(divisor >> 8));
    return &pit_periodic;
}
