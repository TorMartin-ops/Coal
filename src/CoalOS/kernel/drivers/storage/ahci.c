/**
 * @file ahci.c
 * @brief AHCI 1.x host bus adapter driver (see ahci.h): IDENTIFY, READ/WRITE DMA (EXT), FLUSH CACHE (EXT).
 *
 * Each port gets one page for its command list (1 KiB), received-FIS area (256 B) and the command table of slot 0,
 * whose PRDT holds PRDT_MAX entries, plus one bounce page for buffers that a device cannot reach. Completion is
 * polled with a TSC timeout; the port lock yields like the ATA channel lock.
 */
#define LOG_MODULE "ahci"
#include <kernel/drivers/storage/ahci.h>
#include <kernel/drivers/pci.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/core/log.h>
#include <kernel/lib/string.h>
#include <kernel/memory/dma.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/process/scheduler.h>

#define HBA_CAP       0x00
#define HBA_GHC       0x04
#define HBA_IS        0x08
#define HBA_PI        0x0C
#define HBA_VS        0x10
#define CAP_S64A      (1u << 31)
#define CAP_SSS       (1u << 27)
#define GHC_AE        (1u << 31)
#define GHC_IE        (1u << 1)

#define PORT(n)       (0x100u + (n) * 0x80u)
#define P_CLB         0x00
#define P_CLBU        0x04
#define P_FB          0x08
#define P_FBU         0x0C
#define P_IS          0x10
#define P_IE          0x14
#define P_CMD         0x18
#define P_TFD         0x20
#define P_SIG         0x24
#define P_SSTS        0x28
#define P_SERR        0x30
#define P_CI          0x38
#define CMD_ST        (1u << 0)
#define CMD_SUD       (1u << 1)
#define CMD_POD       (1u << 2)
#define CMD_FRE       (1u << 4)
#define CMD_FR        (1u << 14)
#define CMD_CR        (1u << 15)
#define IS_TFES       (1u << 30)
#define TFD_ERR       0x01
#define TFD_DRQ       0x08
#define TFD_BSY       0x80
#define SIG_ATA       0x00000101u

#define ATA_IDENTIFY      0xEC
#define ATA_READ_DMA      0xC8
#define ATA_READ_DMA_EXT  0x25
#define ATA_WRITE_DMA     0xCA
#define ATA_WRITE_DMA_EXT 0x35
#define ATA_FLUSH         0xE7
#define ATA_FLUSH_EXT     0xEA

#define CL_OFF        0x000         /* command list: 32 headers of 32 bytes */
#define FIS_OFF       0x400         /* received FIS */
#define CT_OFF        0x800         /* command table of slot 0: CFIS, ACMD, PRDT at +0x80 */
#define PRDT_MAX      ((4096u - CT_OFF - 0x80u) / 16u)
#define MAX_SECTORS   1024u         /* per command */
#define PRD_MAX_BYTES 0x400000u     /* 4 MiB per entry */
#define MAX_DISKS     8
#define TIMEOUT_MS    10000u
#define SECTOR        512u

struct prd { uint32_t dba, dbau, rsvd, dbc; };
struct cmd_hdr { uint16_t flags, prdtl; uint32_t prdbc, ctba, ctbau, rsvd[4]; };

struct port {
    volatile uint8_t *hba;
    unsigned no;
    bool s64a, lba48;
    uint8_t *mem, *bounce;
    uintptr_t mem_phys, bounce_phys;
    volatile uint8_t busy;
};

static struct port g_ports[MAX_DISKS];
static unsigned g_nports;
static bool g_probed;

static inline uint32_t prd32(const struct port *p, uint32_t reg) { return mmio_read32(p->hba + PORT(p->no) + reg); }
static inline void pwr32(const struct port *p, uint32_t reg, uint32_t v) { mmio_write32(p->hba + PORT(p->no) + reg, v); }

/* Waits until (port register & mask) == want, up to ms milliseconds of TSC time. */
static bool wait_reg(const struct port *p, uint32_t reg, uint32_t mask, uint32_t want, uint32_t ms) {
    uint64_t span = (uint64_t)clock_tsc_khz() * ms, t0 = tsc_read();

    for (uint32_t n = 0;; n++) {
        if ((prd32(p, reg) & mask) == want) return true;
        if (span ? tsc_read() - t0 >= span : n >= ms * 1000u) return false;
        asm volatile("pause");
    }
}

static void port_lock(struct port *p) {
    while (__atomic_exchange_n(&p->busy, 1, __ATOMIC_ACQUIRE)) {
        if (scheduler_is_ready()) yield();
        else asm volatile("pause");
    }
}

static void port_unlock(struct port *p) { __atomic_store_n(&p->busy, 0, __ATOMIC_RELEASE); }

/* Fills slot 0 with a register H2D FIS; the PRDT is filled by the caller. */
static void build_cmd(struct port *p, uint8_t cmd, uint64_t lba, uint32_t count, unsigned nprd, bool write) {
    struct cmd_hdr *h = (struct cmd_hdr *)(p->mem + CL_OFF);
    uint8_t *fis = p->mem + CT_OFF;
    uintptr_t ct = p->mem_phys + CT_OFF;

    memset(h, 0, sizeof(*h));
    h->flags = (uint16_t)(5u | (write ? 1u << 6 : 0));     /* CFL = 5 dwords, W */
    h->prdtl = (uint16_t)nprd;
    h->ctba = (uint32_t)ct;
    h->ctbau = (uint32_t)((uint64_t)ct >> 32);
    memset(fis, 0, 0x80);
    fis[0] = 0x27;                                          /* register FIS, host to device */
    fis[1] = 0x80;                                          /* C: a command */
    fis[2] = cmd;
    fis[4] = (uint8_t)lba;
    fis[5] = (uint8_t)(lba >> 8);
    fis[6] = (uint8_t)(lba >> 16);
    fis[7] = 0x40;                                          /* LBA mode */
    fis[8] = (uint8_t)(lba >> 24);
    fis[9] = (uint8_t)(lba >> 32);
    fis[10] = (uint8_t)(lba >> 40);
    fis[12] = (uint8_t)count;
    fis[13] = (uint8_t)(count >> 8);
}

static void set_prd(struct port *p, unsigned i, uint64_t phys, uint32_t bytes) {
    struct prd *e = (struct prd *)(p->mem + CT_OFF + 0x80) + i;

    e->dba = (uint32_t)phys;
    e->dbau = (uint32_t)(phys >> 32);
    e->rsvd = 0;
    e->dbc = bytes - 1;                                     /* no interrupt on completion */
}

static int issue(struct port *p) {
    if (!wait_reg(p, P_TFD, TFD_BSY | TFD_DRQ, 0, TIMEOUT_MS)) return BLOCK_ERR_TIMEOUT;
    pwr32(p, P_IS, 0xFFFFFFFFu);
    asm volatile("mfence" ::: "memory");
    pwr32(p, P_CI, 1);
    uint64_t span = (uint64_t)clock_tsc_khz() * TIMEOUT_MS, t0 = tsc_read();
    for (uint64_t n = 0;; n++) {
        if (prd32(p, P_IS) & IS_TFES) break;
        if (!(prd32(p, P_CI) & 1)) {
            asm volatile("mfence" ::: "memory");
            return (prd32(p, P_TFD) & TFD_ERR) ? BLOCK_ERR_DEV_ERR : BLOCK_ERR_OK;
        }
        if (span ? tsc_read() - t0 >= span : n >= (uint64_t)TIMEOUT_MS * 1000u) return BLOCK_ERR_TIMEOUT;
        asm volatile("pause");
    }
    LOG_WARN("port %u: task file error, tfd %x serr %x", p->no, prd32(p, P_TFD), prd32(p, P_SERR));
    pwr32(p, P_CMD, prd32(p, P_CMD) & ~CMD_ST);               /* recover: restart the command engine */
    wait_reg(p, P_CMD, CMD_CR, 0, 500);
    pwr32(p, P_SERR, 0xFFFFFFFFu);
    pwr32(p, P_IS, 0xFFFFFFFFu);
    pwr32(p, P_CMD, prd32(p, P_CMD) | CMD_ST);
    return BLOCK_ERR_DEV_ERR;
}

static bool reachable(const struct port *p, const void *buf, size_t len) {
    if (!dma_reachable(buf, len) || ((uintptr_t)buf & 1)) return false;
    return p->s64a || dma_phys(buf) + len <= 0x100000000ull;
}

/* One command for up to MAX_SECTORS sectors and PRDT_MAX regions starting at segment *si, sector *so of it. */
static int rw_direct(struct port *p, uint64_t *lba, const blk_seg_t *segs, unsigned nseg, unsigned *si, uint32_t *so,
                     bool write) {
    uint32_t sectors = 0;
    unsigned n = 0;

    while (*si < nseg && n < PRDT_MAX && sectors < MAX_SECTORS) {
        uint32_t take = MIN(segs[*si].sectors - *so, MAX_SECTORS - sectors);
        uint8_t *buf = (uint8_t *)segs[*si].buf + (size_t)*so * SECTOR;
        uint32_t bytes = take * SECTOR;
        while (bytes && n < PRDT_MAX) {
            uint32_t b = MIN(bytes, PRD_MAX_BYTES);
            set_prd(p, n++, dma_phys(buf), b);
            buf += b;
            bytes -= b;
        }
        if (bytes) take -= bytes / SECTOR;                  /* PRDT full: the rest goes in the next command */
        sectors += take;
        *so += take;
        if (*so == segs[*si].sectors) { (*si)++; *so = 0; }
        if (bytes) break;
    }
    uint8_t cmd = p->lba48 ? (write ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT) : (write ? ATA_WRITE_DMA : ATA_READ_DMA);
    build_cmd(p, cmd, *lba, sectors, n, write);
    int r = issue(p);
    *lba += sectors;
    return r;
}

static int ahci_rw(block_device_t *dev, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write) {
    struct port *p = dev->priv;
    bool direct = true;
    int r = BLOCK_ERR_OK;

    if (!p->lba48 && lba + 1 > 0x10000000ull) return BLOCK_ERR_BOUNDS;
    for (unsigned i = 0; i < nseg; i++) direct &= reachable(p, segs[i].buf, (size_t)segs[i].sectors * SECTOR);
    port_lock(p);
    if (direct) {
        unsigned si = 0;
        uint32_t so = 0;
        while (r == BLOCK_ERR_OK && si < nseg) {
            if (!p->lba48 && lba + MAX_SECTORS > 0x10000000ull) { r = BLOCK_ERR_BOUNDS; break; }
            r = rw_direct(p, &lba, segs, nseg, &si, &so, write);
        }
    } else {                                                /* through the bounce page, 8 sectors at a time */
        for (unsigned i = 0; r == BLOCK_ERR_OK && i < nseg; i++) {
            for (uint32_t done = 0; r == BLOCK_ERR_OK && done < segs[i].sectors;) {
                uint32_t n = MIN(segs[i].sectors - done, 4096u / SECTOR);
                uint8_t *buf = (uint8_t *)segs[i].buf + (size_t)done * SECTOR;
                if (write) memcpy(p->bounce, buf, n * SECTOR);
                set_prd(p, 0, p->bounce_phys, n * SECTOR);
                build_cmd(p, p->lba48 ? (write ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT) : (write ? ATA_WRITE_DMA : ATA_READ_DMA),
                          lba, n, 1, write);
                r = issue(p);
                if (r == BLOCK_ERR_OK && !write) memcpy(buf, p->bounce, n * SECTOR);
                lba += n;
                done += n;
            }
        }
    }
    port_unlock(p);
    return r;
}

static int ahci_flush(block_device_t *dev) {
    struct port *p = dev->priv;

    port_lock(p);
    build_cmd(p, p->lba48 ? ATA_FLUSH_EXT : ATA_FLUSH, 0, 0, 0, false);
    int r = issue(p);
    port_unlock(p);
    return r;
}

static const blk_ops_t ahci_ops = { .rw = ahci_rw, .flush = ahci_flush };

/* Stops the port, gives it its memory, starts it. False when no ATA disk is attached. */
static bool port_start(struct port *p, uint32_t cap) {
    uint32_t ssts = prd32(p, P_SSTS);

    if ((ssts & 0xF) != 3 || prd32(p, P_SIG) != SIG_ATA) return false;     /* no device, or ATAPI / port multiplier */
    pwr32(p, P_CMD, prd32(p, P_CMD) & ~CMD_ST);
    if (!wait_reg(p, P_CMD, CMD_CR, 0, 500)) return false;
    pwr32(p, P_CMD, prd32(p, P_CMD) & ~CMD_FRE);
    if (!wait_reg(p, P_CMD, CMD_FR, 0, 500)) return false;

    p->mem = dma_alloc_coherent(4096, &p->mem_phys);
    p->bounce = dma_alloc_coherent(4096, &p->bounce_phys);
    if (!p->mem || !p->bounce) return false;
    if (!p->s64a && (p->mem_phys >= 0x100000000ull || p->bounce_phys >= 0x100000000ull)) return false;
    pwr32(p, P_CLB, (uint32_t)(p->mem_phys + CL_OFF));
    pwr32(p, P_CLBU, (uint32_t)((uint64_t)(p->mem_phys + CL_OFF) >> 32));
    pwr32(p, P_FB, (uint32_t)(p->mem_phys + FIS_OFF));
    pwr32(p, P_FBU, (uint32_t)((uint64_t)(p->mem_phys + FIS_OFF) >> 32));
    pwr32(p, P_IE, 0);
    pwr32(p, P_SERR, 0xFFFFFFFFu);
    pwr32(p, P_IS, 0xFFFFFFFFu);
    pwr32(p, P_CMD, prd32(p, P_CMD) | CMD_FRE | ((cap & CAP_SSS) ? CMD_SUD | CMD_POD : 0));
    if (!wait_reg(p, P_TFD, TFD_BSY | TFD_DRQ, 0, 1000)) return false;
    pwr32(p, P_CMD, prd32(p, P_CMD) | CMD_ST);
    return true;
}

static bool identify(struct port *p, uint64_t *sectors) {
    uint16_t *id = (uint16_t *)p->bounce;

    memset(id, 0, 512);
    set_prd(p, 0, p->bounce_phys, 512);
    build_cmd(p, ATA_IDENTIFY, 0, 0, 1, false);
    ((uint8_t *)p->mem + CT_OFF)[7] = 0;                    /* IDENTIFY: device register 0 */
    if (issue(p) != BLOCK_ERR_OK) return false;
    if (!(id[49] & (1u << 9))) return false;                /* no LBA */
    p->lba48 = (id[83] & (1u << 10)) != 0;
    *sectors = p->lba48 ? ((uint64_t)id[100] | (uint64_t)id[101] << 16 | (uint64_t)id[102] << 32 | (uint64_t)id[103] << 48)
                        : ((uint32_t)id[60] | (uint32_t)id[61] << 16);
    return *sectors != 0;
}

struct probe_ctx { unsigned found; };
static uint64_t g_sectors[MAX_DISKS];

static bool probe_visit(const pci_dev_t *d, uint16_t vendor, uint16_t device, void *arg) {
    (void)vendor; (void)device; (void)arg;
    if ((pci_read32(d, 0x08) >> 8) != 0x010601u) return false;            /* class: mass storage, SATA, AHCI 1.0 */
    uint64_t abar;
    if (!pci_bar_base(d, 5, &abar)) return false;
    pci_write32(d, PCI_COMMAND, pci_read32(d, PCI_COMMAND) | PCI_CMD_MEMORY | PCI_CMD_MASTER);
    volatile uint8_t *hba = ioremap(abar, 0x1100);
    if (!hba) return false;
    mmio_write32(hba + HBA_GHC, mmio_read32(hba + HBA_GHC) | GHC_AE);
    mmio_write32(hba + HBA_GHC, mmio_read32(hba + HBA_GHC) & ~GHC_IE);
    uint32_t cap = mmio_read32(hba + HBA_CAP), pi = mmio_read32(hba + HBA_PI), vs = mmio_read32(hba + HBA_VS);
    LOG_INFO("controller %02x:%02x.%u: AHCI %u.%u, ports %x%s", d->bus, d->slot, d->func, vs >> 16, (vs >> 8) & 0xFF, pi,
             (cap & CAP_S64A) ? ", 64-bit" : "");
    for (unsigned n = 0; n < 32 && g_nports < MAX_DISKS; n++) {
        if (!(pi & (1u << n))) continue;
        struct port *p = &g_ports[g_nports];
        memset(p, 0, sizeof(*p));
        p->hba = hba;
        p->no = n;
        p->s64a = (cap & CAP_S64A) != 0;
        uint64_t sectors;
        if (!port_start(p, cap) || !identify(p, &sectors)) continue;
        g_sectors[g_nports] = sectors;
        LOG_INFO("sd%c: port %u, %u MiB, LBA%d", 'a' + g_nports, n, (uint32_t)(sectors >> 11), p->lba48 ? 48 : 28);
        g_nports++;
    }
    return false;                                           /* every controller */
}

int ahci_attach(const char *name, block_device_t *dev) {
    if (!name || strlen(name) != 3 || name[0] != 's' || name[1] != 'd' || name[2] < 'a' || name[2] >= 'a' + MAX_DISKS)
        return BLOCK_ERR_PARAMS;
    if (!g_probed) {
        g_probed = true;
        pci_scan(probe_visit, NULL);
    }
    unsigned i = (unsigned)(name[2] - 'a');
    if (i >= g_nports) return BLOCK_ERR_NO_DEV;
    memset(dev, 0, sizeof(*dev));
    dev->ops = &ahci_ops;
    dev->priv = &g_ports[i];
    dev->device_name = name;
    dev->sector_size = SECTOR;
    dev->total_sectors = g_sectors[i];
    dev->lba48_supported = g_ports[i].lba48;
    dev->initialized = true;
    return BLOCK_ERR_OK;
}
