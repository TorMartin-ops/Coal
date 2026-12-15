/**
 * @file virtio_selftest.c
 * @brief Debug-kernel test of the virtqueue against a device that lies: a fake transport and a driver of our own,
 *        the test plays the device by writing the used ring directly.
 *
 * Every lie must end in a failed, reset device and never in a write outside the buffers or a freed descriptor
 * chain handed out twice. Run by `ksan_test 100` (user program sec_test calls it); the result is the number of
 * failed checks.
 */
#define LOG_MODULE "virtio-selftest"

#include "../drivers/virtio/virtqueue.h"
#include <kernel/core/log.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/dma.h>
#include <kernel/lib/string.h>

#define QSIZE 8

static unsigned g_status_writes, g_failed_calls;
static uint8_t g_status;

static uint8_t t_get_status(virtio_device_t *d) { (void)d; return g_status; }
static void t_set_status(virtio_device_t *d, uint8_t s) { (void)d; g_status = s; g_status_writes++; }
static uint64_t t_get_features(virtio_device_t *d) { (void)d; return 0; }
static void t_set_features(virtio_device_t *d, uint64_t f) { (void)d; (void)f; }
static void t_get_config(virtio_device_t *d, unsigned o, void *b, unsigned n) { (void)d; (void)o; memset(b, 0, n); }
static void t_set_config(virtio_device_t *d, unsigned o, const void *b, unsigned n) { (void)d; (void)o; (void)b; (void)n; }
static unsigned t_queue_max(virtio_device_t *d, unsigned i) { (void)d; (void)i; return QSIZE; }
static int t_queue_enable(virtio_device_t *d, virtqueue_t *vq) { (void)d; (void)vq; return 0; }
static void t_notify(virtio_device_t *d, virtqueue_t *vq) { (void)d; (void)vq; }
static uint32_t t_ack_irq(virtio_device_t *d) { (void)d; return 0; }

static const virtio_transport_ops_t fake_ops = {
    t_get_status, t_set_status, t_get_features, t_set_features, t_get_config, t_set_config,
    t_queue_max, t_queue_enable, t_notify, t_ack_irq,
};

static void drv_failed(virtio_device_t *d) { (void)d; g_failed_calls++; }
static const virtio_driver_t fake_driver = { .name = "fake", .id = 0xFFFF, .failed = drv_failed };

static int g_bad, g_first;
#define EXPECT(cond) do { if (!(cond)) { LOG_ERROR("check failed: %s (line %d)", #cond, __LINE__); g_bad++; if (!g_first) g_first = __LINE__; } } while (0)

/* The device completes `id` with `len`. */
static void complete(virtqueue_t *vq, unsigned slot_idx, uint32_t id, uint32_t len) {
    vq->used->ring[slot_idx & (vq->num - 1)].id = id;
    vq->used->ring[slot_idx & (vq->num - 1)].len = len;
    vq->used->idx = (uint16_t)(slot_idx + 1);
}

static virtqueue_t *fresh(virtio_device_t *d) {
    memset(d, 0, sizeof(*d));
    d->ops = &fake_ops;
    d->driver = &fake_driver;
    g_status = VIRTIO_STATUS_DRIVER_OK;
    g_failed_calls = 0;
    return virtio_queue_create(d, 0, QSIZE, NULL);
}

static void teardown(virtio_device_t *d) { (void)d; /* the ring memory stays: the test kernel is short-lived */ }

long virtio_selftest(void) {
    virtio_device_t d;
    virtqueue_t *vq;
    uint8_t *a = dma_kmalloc(64), *b = dma_kmalloc(64);  /* a KFENCE-sampled kmalloc is not direct mapped: vq_add refuses it */
    uint32_t len = 0;
    vq_sg_t out = { a, 16 }, in = { b, 32 }, two[2];

    g_bad = 0;
    g_first = 0;
    if (!a || !b) return -ENOMEM;

    /* an honest device: chains come back in order with their cookies and the descriptors are reusable */
    vq = fresh(&d);
    EXPECT(vq != NULL);
    if (!vq) return -ENOMEM;
    two[0] = out; two[1] = in;
    EXPECT(vq_add(vq, two, 1, 1, (void *)0x11) == 0);
    EXPECT(vq_add(vq, &out, 1, 0, (void *)0x22) == 0);
    EXPECT(vq_free(vq) == QSIZE - 3);
    complete(vq, 0, 0, 20);
    EXPECT(vq_get_buf(vq, &len) == (void *)0x11 && len == 20);
    vq->used->ring[1].id = 2; vq->used->ring[1].len = 0; vq->used->idx = 2;
    EXPECT(vq_get_buf(vq, &len) == (void *)0x22 && len == 0);
    EXPECT(vq_free(vq) == QSIZE && !vq_broken(vq) && !d.failed);
    for (unsigned i = 0; i < 3 * QSIZE; i++) {          /* the free list survives many rounds */
        EXPECT(vq_add(vq, two, 1, 1, (void *)(uintptr_t)(0x100 + i)) == 0);
        uint16_t id = vq->avail->ring[(uint16_t)(vq->avail_idx - 1) & (QSIZE - 1)];
        complete(vq, vq->last_used, id, 32);
        EXPECT(vq_get_buf(vq, &len) == (void *)(uintptr_t)(0x100 + i) && len == 32);
    }
    EXPECT(vq_free(vq) == QSIZE && !d.failed);
    teardown(&d);

    /* an id beyond the queue */
    vq = fresh(&d);
    EXPECT(vq && vq_add(vq, two, 1, 1, (void *)1) == 0);
    complete(vq, 0, QSIZE, 0);
    EXPECT(vq_get_buf(vq, &len) == NULL && vq_broken(vq) && d.failed && g_failed_calls == 1);
    EXPECT(g_status == VIRTIO_STATUS_FAILED);
    EXPECT(vq_add(vq, two, 1, 1, (void *)2) == -EIO && vq_get_buf(vq, &len) == NULL);
    teardown(&d);

    /* an id that is in range but was never submitted */
    vq = fresh(&d);
    EXPECT(vq && vq_add(vq, two, 1, 1, (void *)1) == 0);
    complete(vq, 0, 5, 0);
    EXPECT(vq_get_buf(vq, &len) == NULL && d.failed);
    teardown(&d);

    /* the same chain completed twice */
    vq = fresh(&d);
    EXPECT(vq && vq_add(vq, two, 1, 1, (void *)0x31) == 0 && vq_add(vq, two, 1, 1, (void *)0x32) == 0);
    complete(vq, 0, 0, 8);
    EXPECT(vq_get_buf(vq, &len) == (void *)0x31);
    complete(vq, 1, 0, 8);
    EXPECT(vq_get_buf(vq, &len) == NULL && d.failed);
    EXPECT(vq_free(vq) == QSIZE - 2);                   /* the bogus completion freed nothing: only the first chain is back */
    teardown(&d);

    /* more bytes than the device-writable part holds */
    vq = fresh(&d);
    EXPECT(vq && vq_add(vq, two, 1, 1, (void *)1) == 0);
    complete(vq, 0, 0, 0xFFFFFFFFu);
    EXPECT(vq_get_buf(vq, &len) == NULL && d.failed);
    teardown(&d);
    vq = fresh(&d);
    EXPECT(vq && vq_add(vq, two, 1, 1, (void *)1) == 0);
    complete(vq, 0, 0, 33);                             /* one byte too many */
    EXPECT(vq_get_buf(vq, &len) == NULL && d.failed);
    teardown(&d);

    /* a length on a buffer the device only reads is ignored */
    vq = fresh(&d);
    EXPECT(vq && vq_add(vq, &out, 1, 0, (void *)1) == 0);
    complete(vq, 0, 0, 0x7fffffff);
    EXPECT(vq_get_buf(vq, &len) == (void *)1 && len == 0 && !d.failed);
    teardown(&d);

    /* the device claims more completions than there are buffers */
    vq = fresh(&d);
    EXPECT(vq && vq_add(vq, two, 1, 1, (void *)1) == 0);
    vq->used->ring[0].id = 0;
    vq->used->ring[0].len = 4;
    vq->used->idx = 1 + QSIZE;
    EXPECT(vq_get_buf(vq, &len) == NULL && d.failed);
    teardown(&d);

    kfree(a);
    kfree(b);
    return g_bad ? (long)g_first : 0;           /* the line of the first failed check */
}
