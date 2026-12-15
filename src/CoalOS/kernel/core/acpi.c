/**
 * @file acpi.c
 * @brief ACPI table parsing without AML: MADT (CPUs), FADT (PM1 control, reset register), DSDT (_S5 package).
 *
 * The tables are read through the boot direct map of the first 4 GiB, before memory_init(); nothing is kept but
 * a few numbers. QEMU, KVM, VirtualBox, VMware and Hyper-V generation 1 all describe their CPUs in the MADT and
 * their power-off register in the FADT; only QEMU's is at port 0x604 with sleep type 0, which is all the kernel
 * knew before.
 */
#define LOG_MODULE "acpi"
#include <kernel/core/acpi.h>
#include <kernel/core/boot_info.h>
#include <kernel/core/log.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/lib/port_io.h>
#include <kernel/lib/string.h>
#include <kernel/memory/paging.h>

#define LOW_4G          0x100000000ull
#define FADT_RESET_SUP  (1u << 10)
#define FADT_HW_REDUCED (1u << 20)
#define GAS_MEMORY      0
#define GAS_IO          1
#define PM1_SCI_EN      0x0001
#define PM1_SLP_EN      0x2000
#define PM1_SLP_TYP     0x1C00

struct __attribute__((packed)) sdt_header {
    char     sig[4];
    uint32_t length;
    uint8_t  revision, checksum;
    char     oem[6], oem_table[8];
    uint32_t oem_rev, creator, creator_rev;
};

struct __attribute__((packed)) gas {
    uint8_t  space, bit_width, bit_offset, access_size;
    uint64_t address;
};

static uint32_t g_cpu_ids[ACPI_MAX_CPUS];
static unsigned g_cpu_count;

static struct {
    bool     have_fadt, have_s5, hw_reduced, reset_sup;
    uint32_t smi_cmd, pm1a_cnt, pm1b_cnt;
    uint8_t  acpi_enable, slp_typa, slp_typb, reset_value;
    struct gas reset_reg, sleep_ctl;
} g_pm;

static bool sum_ok(const void *p, size_t len) {
    uint8_t s = 0;

    for (size_t i = 0; i < len; i++) s = (uint8_t)(s + ((const uint8_t *)p)[i]);
    return s == 0;
}

/* A table below 4 GiB (the boot direct map) with a valid checksum, else NULL. */
static const struct sdt_header *table_at(uint64_t phys) {
    if (!phys || phys + sizeof(struct sdt_header) > LOW_4G) return NULL;
    const struct sdt_header *h = phys_to_virt((uintptr_t)phys);
    if (h->length < sizeof(*h) || phys + h->length > LOW_4G || h->length > (16u << 20)) return NULL;
    return sum_ok(h, h->length) ? h : NULL;
}

static uintptr_t rsdp_valid(uintptr_t phys) {
    const uint8_t *p = phys_to_virt(phys);

    if (memcmp(p, "RSD PTR ", 8) != 0 || !sum_ok(p, 20)) return 0;
    if (p[15] >= 2 && !sum_ok(p, 36)) return 0;              /* ACPI 2.0+: the extended checksum too */
    return phys;
}

static uintptr_t rsdp_scan(uintptr_t from, uintptr_t to) {
    for (uintptr_t a = from; a + 20 <= to; a += 16)
        if (rsdp_valid(a)) return a;
    return 0;
}

static uintptr_t rsdp_find(uint32_t magic, uintptr_t boot_info) {
    uintptr_t r = boot_info_rsdp(magic, boot_info);

    if (r && rsdp_valid(r)) return r;
    uintptr_t ebda = (uintptr_t)*(const uint16_t *)phys_to_virt(0x40E) << 4;
    if (ebda >= 0x80000 && ebda < 0xA0000 && (r = rsdp_scan(ebda, ebda + 1024))) return r;
    return rsdp_scan(0xE0000, 0x100000);
}

static void parse_madt(const struct sdt_header *h) {
    const uint8_t *p = (const uint8_t *)h + 44, *end = (const uint8_t *)h + h->length;

    for (; p + 2 <= end && p[1] >= 2 && p + p[1] <= end; p += p[1]) {
        uint32_t id, flags;

        if (p[0] == 0 && p[1] >= 8) {                   /* processor local APIC */
            id = p[3];
            memcpy(&flags, p + 4, 4);
        } else if (p[0] == 9 && p[1] >= 16) {           /* processor local x2APIC */
            memcpy(&id, p + 4, 4);
            memcpy(&flags, p + 8, 4);
            if (id > 0xFE) continue;                    /* xAPIC mode reaches ids up to 254 only */
        } else {
            continue;
        }
        if (!(flags & 1) || g_cpu_count == ACPI_MAX_CPUS) continue;   /* disabled: a hot-plug slot */
        bool dup = false;
        for (unsigned i = 0; i < g_cpu_count; i++) dup |= g_cpu_ids[i] == id;
        if (!dup) g_cpu_ids[g_cpu_count++] = id;
    }
}

/* One element of the _S5_ package: BytePrefix n, Zero, One, or a bare byte. Returns the bytes used. */
static unsigned aml_small_int(const uint8_t *p, const uint8_t *end, uint8_t *out) {
    if (p >= end) return 0;
    if (*p == 0x0A && p + 1 < end) { *out = p[1]; return 2; }
    if (*p == 0x00 || *p == 0x01) { *out = *p; return 1; }
    if (*p == 0xFF) { *out = 0xFF; return 1; }
    *out = *p;
    return 1;
}

/* Name(_S5_, Package(){ SLP_TYPa, SLP_TYPb, ... }) in the DSDT, found by its byte pattern. */
static void parse_s5(const struct sdt_header *dsdt) {
    const uint8_t *p = (const uint8_t *)dsdt + sizeof(*dsdt), *end = (const uint8_t *)dsdt + dsdt->length;

    for (; p + 8 < end; p++) {
        if (memcmp(p, "_S5_", 4) != 0) continue;
        if (!(p[-1] == 0x08 || (p[-2] == 0x08 && p[-1] == '\\')) || p[4] != 0x12) continue;
        const uint8_t *q = p + 5;
        q += 1 + (*q >> 6);                             /* PkgLength */
        q++;                                            /* NumElements */
        unsigned n = aml_small_int(q, end, &g_pm.slp_typa);
        if (!n) return;
        if (!aml_small_int(q + n, end, &g_pm.slp_typb)) g_pm.slp_typb = g_pm.slp_typa;
        g_pm.have_s5 = true;
        return;
    }
}

static void parse_fadt(const struct sdt_header *h) {
    const uint8_t *f = (const uint8_t *)h;
    uint32_t dsdt32 = 0, flags = 0;
    uint64_t dsdt64 = 0;

    g_pm.have_fadt = true;
    memcpy(&dsdt32, f + 40, 4);
    memcpy(&g_pm.smi_cmd, f + 48, 4);
    g_pm.acpi_enable = f[52];
    memcpy(&g_pm.pm1a_cnt, f + 64, 4);
    memcpy(&g_pm.pm1b_cnt, f + 68, 4);
    if (h->length >= 116) memcpy(&flags, f + 112, 4);
    if (h->length >= 129) {
        memcpy(&g_pm.reset_reg, f + 116, sizeof(struct gas));
        g_pm.reset_value = f[128];
        g_pm.reset_sup = (flags & FADT_RESET_SUP) != 0;
    }
    if (h->length >= 148) memcpy(&dsdt64, f + 140, 8);
    if (h->length >= 196 && !g_pm.pm1a_cnt) {           /* X_PM1a_CNT_BLK when only the extended one is set */
        struct gas x;
        memcpy(&x, f + 172, sizeof(x));
        if (x.space == GAS_IO && x.address < 0x10000) g_pm.pm1a_cnt = (uint32_t)x.address;
    }
    if (h->length >= 256) memcpy(&g_pm.sleep_ctl, f + 244, sizeof(struct gas));
    g_pm.hw_reduced = (flags & FADT_HW_REDUCED) != 0;

    const struct sdt_header *dsdt = table_at(dsdt64 ? dsdt64 : dsdt32);
    if (!dsdt && dsdt64) dsdt = table_at(dsdt32);
    if (dsdt) parse_s5(dsdt);
}

void acpi_init(uint32_t magic, uintptr_t boot_info) {
    uintptr_t rsdp = rsdp_find(magic, boot_info);

    if (!rsdp) { LOG_INFO("no ACPI tables"); return; }
    const uint8_t *r = phys_to_virt(rsdp);
    uint32_t rsdt;
    uint64_t xsdt = 0;
    memcpy(&rsdt, r + 16, 4);
    if (r[15] >= 2) memcpy(&xsdt, r + 24, 8);

    const struct sdt_header *root = xsdt ? table_at(xsdt) : NULL;
    unsigned width = 8;
    if (!root) { root = table_at(rsdt); width = 4; }
    if (!root) { LOG_WARN("RSDP at %p but no valid RSDT/XSDT", (void *)rsdp); return; }

    const uint8_t *e = (const uint8_t *)root + sizeof(*root);
    unsigned n = (root->length - (uint32_t)sizeof(*root)) / width;
    for (unsigned i = 0; i < n; i++) {
        uint64_t a = 0;
        memcpy(&a, e + i * width, width);
        const struct sdt_header *t = table_at(a);
        if (!t) continue;
        if (memcmp(t->sig, "APIC", 4) == 0 && !g_cpu_count) parse_madt(t);
        else if (memcmp(t->sig, "FACP", 4) == 0 && !g_pm.have_fadt) parse_fadt(t);
    }
    LOG_INFO("%.6s: %u CPUs in the MADT, PM1a_CNT %x, S5 %s%u, reset %s", (const char *)r + 9, g_cpu_count,
             g_pm.pm1a_cnt, g_pm.have_s5 ? "" : "missing ", g_pm.slp_typa, g_pm.reset_sup ? "register" : "none");
}

unsigned acpi_cpu_count(void) { return g_cpu_count; }

uint32_t acpi_cpu_apic_id(unsigned i) { return i < g_cpu_count ? g_cpu_ids[i] : 0; }

/* Waits about ms milliseconds by the TSC; without a calibrated TSC, a bounded number of port reads (~1 us each). */
static void delay_ms(uint32_t ms) {
    uint64_t span = (uint64_t)clock_tsc_khz() * ms, t0 = tsc_read();

    if (!span) { for (uint32_t i = 0; i < ms * 1000u; i++) (void)inb(0x80); return; }
    while (tsc_read() - t0 < span) asm volatile("pause");
}

static void gas_write8(const struct gas *g, uint8_t v) {
    if (g->space == GAS_IO && g->address && g->address < 0x10000) {
        outb((uint16_t)g->address, v);
    } else if (g->space == GAS_MEMORY && g->address) {
        volatile uint8_t *m = (volatile uint8_t *)ioremap(g->address, 1);
        if (m) *m = v;
    }
}

static void __attribute__((noreturn)) halt_forever(void) {
    for (;;) asm volatile("cli; hlt");
}

void acpi_power_off(void) {
    asm volatile("cli");
    if (g_pm.have_s5 && g_pm.hw_reduced && g_pm.sleep_ctl.address) {      /* hardware-reduced ACPI (QEMU microvm) */
        gas_write8(&g_pm.sleep_ctl, (uint8_t)(((g_pm.slp_typa & 7) << 2) | (1u << 5)));
        delay_ms(100);
    }
    if (g_pm.have_s5 && g_pm.pm1a_cnt && g_pm.pm1a_cnt < 0x10000) {
        if (g_pm.smi_cmd && g_pm.acpi_enable && !(inw((uint16_t)g_pm.pm1a_cnt) & PM1_SCI_EN)) {
            outb((uint16_t)g_pm.smi_cmd, g_pm.acpi_enable);   /* hand the PM registers from SMM to the OS */
            for (int i = 0; i < 300 && !(inw((uint16_t)g_pm.pm1a_cnt) & PM1_SCI_EN); i++) delay_ms(1);
        }
        uint16_t v = (uint16_t)(inw((uint16_t)g_pm.pm1a_cnt) & ~PM1_SLP_TYP);
        outw((uint16_t)g_pm.pm1a_cnt, (uint16_t)(v | ((g_pm.slp_typa & 7) << 10) | PM1_SLP_EN));
        if (g_pm.pm1b_cnt && g_pm.pm1b_cnt < 0x10000) {
            v = (uint16_t)(inw((uint16_t)g_pm.pm1b_cnt) & ~PM1_SLP_TYP);
            outw((uint16_t)g_pm.pm1b_cnt, (uint16_t)(v | ((g_pm.slp_typb & 7) << 10) | PM1_SLP_EN));
        }
        delay_ms(100);
    }
    outw(0x604, 0x2000);            /* QEMU (PIIX4 and ICH9 PM at 0x600, S5 = 0) */
    outw(0xB004, 0x2000);           /* Bochs, old QEMU */
    outw(0x4004, 0x3400);           /* VirtualBox (PM at 0x4000, S5 = 5) */
    halt_forever();
}

void acpi_reboot(void) {
    asm volatile("cli");
    if (g_pm.reset_sup) {                                  /* also the way to reset a hardware-reduced machine */
        gas_write8(&g_pm.reset_reg, g_pm.reset_value);
        delay_ms(50);
    }
    outb(0xCF9, 0x02);              /* reset control register (PIIX3/4, ICH): system reset, then a hard one */
    delay_ms(1);
    outb(0xCF9, 0x06);
    delay_ms(50);
    for (int i = 0; i < 10000 && (inb(0x64) & 0x02); i++) (void)inb(0x80);
    outb(0x64, 0xFE);               /* pulse the CPU reset line through the keyboard controller */
    delay_ms(50);
    struct __attribute__((packed)) { uint16_t limit; uint64_t base; } idtr = { 0, 0 };
    asm volatile("lidt %0; int3" : : "m"(idtr));       /* triple fault */
    halt_forever();
}
