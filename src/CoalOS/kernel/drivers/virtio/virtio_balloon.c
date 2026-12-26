/**
 * @file virtio_balloon.c
 * @brief virtio-balloon, only its free page reporting: tells the host which memory the guest does not use.
 *
 * The host drops the pages of a reported block; the next touch gives new ones. There is no balloon: the device's requests to inflate
 * are ignored. A block is off the free lists while the host has it (buddy_report_take()), so a batch is limited to 32 MiB.
 *
 * A dropped page costs a fault on the host when it is used again. Every command of an agent uses and frees a few MiB, so small amounts
 * wait: PERIOD_MS after 16 MiB have become free, and otherwise every SLOW periods. Boot option: coal.freepages=MS, the period; 0: off.
 */
#define LOG_MODULE "virtio-balloon"

#include <kernel/drivers/virtio/virtio.h>
#include <kernel/drivers/timer/timer.h>
#include <kernel/core/cmdline.h>
#include <kernel/core/log.h>
#include <kernel/lib/string.h>
#include <kernel/memory/buddy.h>
#include <kernel/memory/paging.h>

/* Feature bits. The queues of the ones offered follow inflate (0) and deflate (1) in this order. */
#define F_STATS_VQ       1
#define F_FREE_PAGE_HINT 3
#define F_REPORTING      5

#define PERIOD_MS   5000
#define SLOW        6                                   /* periods */
#define MANY_PAGES  (16u << 20 >> PAGE_SHIFT)
#define FEW_PAGES   (1u << 20 >> PAGE_SHIFT)
#define BATCH_PAGES ((size_t)1 << BUDDY_MAX_ORDER)
#define BATCH       32

static struct {
    virtio_device_t *dev;
    virtqueue_t *vq;
    struct ktimer timer;
    uint32_t period, waited;
    unsigned n;                                         /* blocks the host has, in block[] */
    uintptr_t block[BATCH];
} g;

static void give_back(bool cold) {
    for (unsigned i = 0; i < g.n; i++) buddy_report_done(g.block[i], cold);
    g.n = 0;
}

/* Interrupts off. */
static void report(void) {
    vq_sg_t sg[BATCH];

    if (g.n || vq_broken(g.vq) || !(g.n = buddy_report_take(g.block, BATCH, BATCH_PAGES))) return;
    for (unsigned i = 0; i < g.n; i++) sg[i] = (vq_sg_t){ phys_to_virt(g.block[i]), (uint32_t)buddy_block_bytes(g.block[i]) };
    if (vq_add(g.vq, sg, 0, g.n, &g)) give_back(false);
    else vq_kick(g.vq);
}

static void tick(struct ktimer *t) {
    size_t warm = buddy_warm_pages();

    if (g.n) g.dev->ops->notify(g.dev, g.vq);           /* a VM copied at the wrong moment: the host is asked again */
    else if (warm >= MANY_PAGES || (warm >= FEW_PAGES && ++g.waited >= SLOW)) {
        g.waited = 0;
        report();
    }
    if (!vq_broken(g.vq)) timer_add(t, g.period);
}

static void reported(virtqueue_t *vq) {
    uint32_t len;

    while (vq_get_buf(vq, &len)) {
        give_back(true);
        if (buddy_warm_pages() >= FEW_PAGES) report();         /* once started, all of it */
    }
}

/* The device is reset: it touches nothing any more, but may have dropped the pages. */
static void failed(virtio_device_t *d) {
    (void)d;
    give_back(true);
}

static int balloon_probe(virtio_device_t *d) {
    char v[12];

    g.period = PERIOD_MS;
    if (cmdline_get("coal.freepages", 0, v, sizeof v)) {
        g.period = 0;
        for (const char *c = v; *c >= '0' && *c <= '9'; c++) g.period = g.period * 10 + (uint32_t)(*c - '0');
    }
    if (g.vq || !g.period || !virtio_has(d, F_REPORTING)) return -1;
    g.vq = virtio_queue_create(d, 2 + virtio_has(d, F_STATS_VQ) + virtio_has(d, F_FREE_PAGE_HINT), BATCH, reported);
    if (!g.vq) return -1;
    g.dev = d;
    g.timer.fn = tick;
    virtio_device_ready(d);
    timer_add(&g.timer, g.period);
    LOG_INFO("free memory goes back to the host");
    return 0;
}

const virtio_driver_t virtio_balloon_driver = {
    .name = "virtio-balloon",
    .id = VIRTIO_ID_BALLOON,
    .features = VIRTIO_FEATURE(F_STATS_VQ) | VIRTIO_FEATURE(F_FREE_PAGE_HINT) | VIRTIO_FEATURE(F_REPORTING),
    .probe = balloon_probe,
    .failed = failed,
};
