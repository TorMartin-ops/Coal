/**
 * @file virtio_blk.c
 * @brief virtio-blk: one request queue, scatter/gather requests, flush.
 *
 * Requests complete from the queue interrupt. A caller sleeps until its own request is done;
 * several tasks may have requests in flight at once.
 */
#define LOG_MODULE "virtio-blk"

#include <kernel/drivers/virtio/virtio.h>
#include <kernel/drivers/virtio/virtio_blk.h>
#include <kernel/drivers/wait.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/drivers/timer/timer.h>
#include <kernel/core/cmdline.h>
#include <kernel/core/log.h>
#include <kernel/memory/dma.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/sync/bkl.h>
#include <kernel/sync/spinlock.h>
#include <kernel/lib/string.h>
#include <kernel/fs/vfs/fs_errno.h>

/* Feature bits */
#define F_SIZE_MAX  1
#define F_SEG_MAX   2
#define F_RO        5
#define F_BLK_SIZE  6
#define F_FLUSH     9

/* Device configuration */
#define CFG_CAPACITY 0
#define CFG_SIZE_MAX 8
#define CFG_SEG_MAX  12
#define CFG_BLK_SIZE 20

/* Request types and status values */
#define T_IN    0
#define T_OUT   1
#define T_FLUSH 4
#define S_OK    0

#define MAX_DISKS     4
#define SECTOR_BYTES  512u
#define MAX_DATA_SEGS 62u               /* descriptors per request besides header and status */

struct blk_request {
    struct { uint32_t type, reserved; uint64_t sector; } hdr;
    uint8_t  status;
    volatile bool done;
};

typedef struct {
    virtio_device_t *vdev;
    virtqueue_t *vq;
    drv_waitq_t wq;                     /* completions and freed descriptors */
    uint64_t capacity;                  /* in 512-byte units */
    uint32_t size_max, seg_max, blk_size;
    bool     read_only, flush;
    unsigned unkicked;                  /* requests of batches in the ring that the device has not been told about */
} virtio_blk_t;

static virtio_blk_t *g_disks[MAX_DISKS];

static void blk_failed(virtio_device_t *d) {
    virtio_blk_t *b = d->priv;

    if (b) drv_wake_all(&b->wq);
}

static void blk_done(virtqueue_t *vq) {
    virtio_blk_t *b = vq_priv(vq);
    struct blk_request *r;

    while ((r = vq_get_buf(vq, NULL))) r->done = true;
    drv_wake_all(&b->wq);
}

/* ---- requests that take a fixed guest time (coal.iodelay=US[:SEED]) --------------------------------------------------
 * Under QEMU's icount the guest clock is the instruction count, but a disk request is finished by the host, in host time:
 * how many instructions other tasks run, or how many idle steps the clock makes, before the completion interrupt arrives
 * depends on how busy the host is. So a guest that waits for the disk does not repeat exactly, and an ordering between
 * a task and the flusher can differ from run to run.
 * With coal.iodelay the caller does not sleep while the device works: the clock event device is stopped and the CPU halts,
 * so no instruction runs and no timer moves the clock until the completion interrupt; the request has then cost no guest
 * time, whatever the host needed. After that the caller sleeps until US microseconds after it issued the request, and the
 * other tasks run in that window, as they would while a real disk works. With SEED the time of each request is drawn
 * from 0..2*US by a generator started from SEED, so one number names one interleaving of disk waits and can be swept.
 * One CPU only (the halted CPU holds the big kernel lock); with more CPUs, or a clock event device that cannot be
 * stopped, requests wait the ordinary way. */
static int g_iodelay = -1;                      /* -1: command line not read yet, 0: off, 1: on */
static uint32_t g_iodelay_us, g_iodelay_rng;

static bool iodelay_on(void) {
    if (g_iodelay < 0) {
        char v[32];
        const char *end = NULL;
        uint64_t us = 0, seed = 0;

        g_iodelay = 0;
        if (cmdline_get("coal.iodelay", 0, v, sizeof v) && cmdline_number(v, &end, &us) && us <= 10000000u) {
            if (end && *end == ':' && cmdline_number(end + 1, NULL, &seed)) g_iodelay_rng = ((uint32_t)seed * 2654435761u) | 1;
            g_iodelay_us = (uint32_t)us;
            if (clockevent_only()) {
                g_iodelay = 1;
                LOG_INFO("every request takes %s%u us of guest time (coal.iodelay)", g_iodelay_rng ? "0 to " : "",
                         g_iodelay_rng ? 2 * g_iodelay_us : g_iodelay_us);
            } else {
                LOG_WARN("coal.iodelay needs the local APIC timer: ignored");
            }
        }
    }
    return g_iodelay > 0 && g_ncpus <= 1;
}

static uint64_t iodelay_next_ns(void) {
    uint32_t x = g_iodelay_rng;

    if (!x) return (uint64_t)g_iodelay_us * 1000;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;                /* xorshift32 */
    g_iodelay_rng = x ? x : 1;
    return (uint64_t)(x % (2 * g_iodelay_us + 1)) * 1000;
}

/* Hands the request to the device and waits for it with the clock held still, then lets the request's guest time pass.
 * Interrupts are off. The clock event device is stopped before the device hears of the request, and a timer interrupt
 * that had fired just before is taken in a window of its own: during the wait the completion is then the only interrupt,
 * and the CPU executes the same instructions whether it arrives before the halt or long after. */
static void issue_fixed(virtio_blk_t *b, const struct blk_request *req) {
    uint64_t issued_ns = clock_ns();

    clockevent_freeze();
    asm volatile("sti; nop; cli" ::: "memory");
    vq_kick(b->vq);
    while (!req->done && !vq_broken(b->vq)) asm volatile("sti; hlt; cli" ::: "memory");     /* the queue interrupt sets req->done */
    clockevent_thaw();
    if (scheduler_is_ready() && g_iodelay_us) clock_sleep_until(issued_ns + iodelay_next_ns());
}

/* Issues one request (header + data + status) and sleeps until the device is done with it. */
static int submit(virtio_blk_t *b, uint32_t type, uint64_t sector, const vq_sg_t *data, unsigned nd) {
    struct blk_request *req = dma_kmalloc(sizeof(*req));  /* kernel stacks are not direct mapped: no DMA from them */
    vq_sg_t sg[MAX_DATA_SEGS + 2];
    unsigned n = 0;

    if (!req) return BLOCK_ERR_IO;
    *req = (struct blk_request){ .hdr = { type, 0, sector }, .status = 0xFF };
    sg[n++] = (vq_sg_t){ &req->hdr, sizeof(req->hdr) };
    for (unsigned i = 0; i < nd; i++) sg[n++] = data[i];
    sg[n++] = (vq_sg_t){ &req->status, 1 };

    uintptr_t fl = local_irq_save();
    int rc;
    while ((rc = vq_add(b->vq, sg, type == T_OUT ? n - 1 : 1, type == T_OUT ? 1 : n - 1, req)) == -ENOSPC)
        drv_wait_uninterruptible(&b->wq);                   /* ring full: wait for a completion */
    if (rc == 0) {
        if (iodelay_on()) {
            issue_fixed(b, req);
        } else {
            vq_kick(b->vq);
            clockevent_io_begin();
            while (!req->done && !vq_broken(b->vq)) drv_wait_uninterruptible(&b->wq);    /* the device owns req until it completes */
            clockevent_io_end();
        }
    }
    local_irq_restore(fl);

    /* A failed device was reset, so it no longer writes into req. */
    int r = rc || !req->done ? BLOCK_ERR_IO : req->status == S_OK ? BLOCK_ERR_OK : req->status == 2 ? BLOCK_ERR_UNSUPPORTED : BLOCK_ERR_IO;
    kfree(req);
    return r;
}

static int blk_rw(block_device_t *dev, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write);

/* Segments outside the direct map (sampled debug-heap objects) go through a buffer the device can reach. */
static int blk_rw_bounce(block_device_t *dev, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write) {
    for (unsigned i = 0; i < nseg; i++) {
        size_t len = (size_t)segs[i].sectors * dev->sector_size;
        blk_seg_t one = segs[i];
        void *bounce = NULL;
        int r;

        if (!dma_reachable(segs[i].buf, len)) {
            bounce = dma_kmalloc(len);
            if (!bounce) return BLOCK_ERR_IO;
            if (write) memcpy(bounce, segs[i].buf, len);
            one.buf = bounce;
        }
        r = blk_rw(dev, lba, &one, 1, write);
        if (bounce) {
            if (!write && r == BLOCK_ERR_OK) memcpy(segs[i].buf, bounce, len);
            kfree(bounce);
        }
        if (r != BLOCK_ERR_OK) return r;
        lba += segs[i].sectors;
    }
    return BLOCK_ERR_OK;
}

static int blk_rw(block_device_t *dev, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write) {
    virtio_blk_t *b = dev->priv;
    uint32_t max_data = b->seg_max ? MIN(b->seg_max, MAX_DATA_SEGS) : MAX_DATA_SEGS;
    uint32_t type = write ? T_OUT : T_IN;
    vq_sg_t data[MAX_DATA_SEGS];
    unsigned nd = 0;
    uint64_t sector = lba * (dev->sector_size / SECTOR_BYTES);      /* where the next descriptor starts */
    uint64_t start = sector;                                         /* first sector of the request being built */

    if (write && b->read_only) return BLOCK_ERR_UNSUPPORTED;
    for (unsigned i = 0; i < nseg; i++)
        if (!dma_reachable(segs[i].buf, (size_t)segs[i].sectors * dev->sector_size)) return blk_rw_bounce(dev, lba, segs, nseg, write);

    for (unsigned i = 0; i < nseg; i++) {
        const uint8_t *p = segs[i].buf;
        uint64_t left = (uint64_t)segs[i].sectors * dev->sector_size;
        while (left) {                                      /* split what the device cannot take in one descriptor */
            uint32_t n = (uint32_t)MIN(left, b->size_max ? b->size_max & ~(SECTOR_BYTES - 1) : (uint64_t)1 << 30);
            if (nd == max_data) {
                int r = submit(b, type, start, data, nd);
                if (r != BLOCK_ERR_OK) return r;
                start = sector;
                nd = 0;
            }
            data[nd++] = (vq_sg_t){ p, n };
            sector += n / SECTOR_BYTES;
            p += n;
            left -= n;
        }
    }
    return nd ? submit(b, type, start, data, nd) : BLOCK_ERR_OK;
}

/* ---- batches (blk_batch_t) -------------------------------------------------------------------------------------------
 * A request of a batch goes into the ring without a notification and without a wait; the first finish tells the device
 * about all of them at once, and their completions come with as few interrupts as the device makes. Under a hypervisor
 * every notification, interrupt and wake-up is a VM exit, which costs far more than the request itself. What cannot go
 * as one request of the ring (memory outside the direct map, more pieces than the descriptors of one request) and
 * every request with coal.iodelay is done at once, the ordinary way. */
static int blk_start(block_device_t *dev, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write, void **tok) {
    virtio_blk_t *b = dev->priv;
    uint32_t max_data = b->seg_max ? MIN(b->seg_max, MAX_DATA_SEGS) : MAX_DATA_SEGS;
    uint64_t sector = lba * (dev->sector_size / SECTOR_BYTES);
    vq_sg_t sg[MAX_DATA_SEGS + 2];
    unsigned n = 1;
    struct blk_request *req;
    int rc;

    *tok = NULL;
    if (write && b->read_only) return BLOCK_ERR_UNSUPPORTED;
    if (iodelay_on()) return blk_rw(dev, lba, segs, nseg, write);
    for (unsigned i = 0; i < nseg; i++) {
        const uint8_t *p = segs[i].buf;
        uint64_t left = (uint64_t)segs[i].sectors * dev->sector_size;

        if (!dma_reachable(segs[i].buf, (size_t)left)) return blk_rw(dev, lba, segs, nseg, write);
        while (left) {
            uint32_t len = (uint32_t)MIN(left, b->size_max ? b->size_max & ~(SECTOR_BYTES - 1) : (uint64_t)1 << 30);

            if (n - 1 == max_data) return blk_rw(dev, lba, segs, nseg, write);
            sg[n++] = (vq_sg_t){ (void *)p, len };
            p += len;
            left -= len;
        }
    }
    req = dma_kmalloc(sizeof(*req));
    if (!req) return BLOCK_ERR_IO;
    *req = (struct blk_request){ .hdr = { write ? T_OUT : T_IN, 0, sector }, .status = 0xFF };
    sg[0] = (vq_sg_t){ &req->hdr, sizeof(req->hdr) };
    sg[n++] = (vq_sg_t){ &req->status, 1 };

    uintptr_t fl = local_irq_save();
    while ((rc = vq_add(b->vq, sg, write ? n - 1 : 1, write ? 1 : n - 1, req)) == -ENOSPC) {
        if (b->unkicked) { vq_kick(b->vq); b->unkicked = 0; }      /* the ring is full of our own: let them go first */
        drv_wait_uninterruptible(&b->wq);
    }
    if (rc == 0) b->unkicked++;
    local_irq_restore(fl);
    if (rc) { kfree(req); return BLOCK_ERR_IO; }
    *tok = req;
    return BLOCK_ERR_OK;
}

static int blk_finish(block_device_t *dev, void *tok) {
    virtio_blk_t *b = dev->priv;
    struct blk_request *req = tok;
    int r;

    if (!req) return BLOCK_ERR_OK;
    uintptr_t fl = local_irq_save();
    if (b->unkicked) { vq_kick(b->vq); b->unkicked = 0; }
    if (!req->done) {
        clockevent_io_begin();
        while (!req->done && !vq_broken(b->vq)) drv_wait_uninterruptible(&b->wq);
        clockevent_io_end();
    }
    local_irq_restore(fl);
    r = !req->done ? BLOCK_ERR_IO : req->status == S_OK ? BLOCK_ERR_OK : req->status == 2 ? BLOCK_ERR_UNSUPPORTED : BLOCK_ERR_IO;
    kfree(req);                                             /* a failed device was reset: it no longer writes into req */
    return r;
}

static int blk_flush(block_device_t *dev) {
    virtio_blk_t *b = dev->priv;
    return b->flush ? submit(b, T_FLUSH, 0, NULL, 0) : BLOCK_ERR_OK;
}

static const blk_ops_t virtio_blk_ops = { blk_rw, blk_flush, blk_start, blk_finish };

void virtio_blk_log_state(void) {
    for (unsigned i = 0; i < MAX_DISKS; i++)
        if (g_disks[i]) vq_log_state(g_disks[i]->vq);
}

int virtio_blk_attach(const char *name, block_device_t *dev) {
    unsigned idx = (unsigned)(name[2] - 'a');

    if (strlen(name) != 3 || name[0] != 'v' || name[1] != 'd' || idx >= MAX_DISKS) return BLOCK_ERR_PARAMS;
    virtio_blk_t *b = g_disks[idx];
    if (!b) return BLOCK_ERR_NO_DEV;

    memset(dev, 0, sizeof(*dev));
    dev->ops = &virtio_blk_ops;
    dev->priv = b;
    dev->device_name = name;
    dev->sector_size = b->blk_size;
    dev->total_sectors = b->capacity >> __builtin_ctz(b->blk_size / SECTOR_BYTES);
    dev->initialized = dev->total_sectors != 0;
    return dev->initialized ? BLOCK_ERR_OK : BLOCK_ERR_NO_DEV;
}

static int blk_probe(virtio_device_t *d) {
    unsigned idx = 0;
    while (idx < MAX_DISKS && g_disks[idx]) idx++;
    if (idx == MAX_DISKS) return -1;

    virtio_blk_t *b = kmalloc(sizeof(*b));
    if (!b) return -1;
    memset(b, 0, sizeof(*b));
    b->vdev = d;
    virtio_read_config(d, CFG_CAPACITY, &b->capacity, sizeof(b->capacity));
    if (virtio_has(d, F_SIZE_MAX)) virtio_read_config(d, CFG_SIZE_MAX, &b->size_max, sizeof(b->size_max));
    if (virtio_has(d, F_SEG_MAX)) virtio_read_config(d, CFG_SEG_MAX, &b->seg_max, sizeof(b->seg_max));
    b->blk_size = SECTOR_BYTES;
    if (virtio_has(d, F_BLK_SIZE)) virtio_read_config(d, CFG_BLK_SIZE, &b->blk_size, sizeof(b->blk_size));
    if (b->blk_size < SECTOR_BYTES || b->blk_size > 8192 || (b->blk_size & (b->blk_size - 1))) b->blk_size = SECTOR_BYTES;
    if (b->size_max && b->size_max < SECTOR_BYTES) { kfree(b); return -1; }
    b->read_only = virtio_has(d, F_RO);
    b->flush = virtio_has(d, F_FLUSH);

    b->vq = virtio_queue_create(d, 0, 256, blk_done);
    if (!b->vq) { kfree(b); return -1; }
    vq_set_priv(b->vq, b);
    g_disks[idx] = b;
    d->priv = b;
    virtio_device_ready(d);
    LOG_INFO("vd%c: %u MiB%s", 'a' + idx, (unsigned)(b->capacity / 2048), b->read_only ? ", read-only" : "");
    return 0;
}

const virtio_driver_t virtio_blk_driver = {
    .name = "virtio-blk",
    .id = VIRTIO_ID_BLOCK,
    .features = VIRTIO_FEATURE(F_SIZE_MAX) | VIRTIO_FEATURE(F_SEG_MAX) | VIRTIO_FEATURE(F_RO) |
                VIRTIO_FEATURE(F_BLK_SIZE) | VIRTIO_FEATURE(F_FLUSH),
    .probe = blk_probe,
    .failed = blk_failed,
};
