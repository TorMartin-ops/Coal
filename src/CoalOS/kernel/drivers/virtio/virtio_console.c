/**
 * @file virtio_console.c
 * @brief virtio-console as /dev/hvc0: a byte stream in both directions, and optionally the kernel log.
 *
 * Port 0 (queue 0 receives, queue 1 transmits) is /dev/hvc0. Received buffers wait in a list
 * that read() copies from and hands back to the device; when all of them wait, the host cannot send
 * until the reader catches up. read() blocks, write() blocks while every transmit buffer is with the
 * device.
 *
 * Notifications and interrupts are VM exits under a hypervisor, and QEMU fills one 4 KiB buffer at a
 * time, so 32 MiB used to cost 11,000 of each. Drained buffers are now given back half a queue at a time,
 * a reader that knows how much is coming says so (HVC_IOC_RCVLOWAT) and is woken once for it, and
 * a transmit completion interrupts only when a writer waits for the buffer. "console=hvc0" on the command line sends kernel log
 * lines through the emergency-write register.
 *
 * With MULTIPORT the device may also have port 1 (queues 4 and 5), which appears as /dev/vport0p1
 * when the device announces it on the control queues (2 and 3). A port that is not a console is
 * the one to use for a byte stream that must not lose data: the host keeps a transmit buffer
 * until it has delivered all of it, so write() waits for a slow reader on the host side, while a
 * console port's output is thrown away when the host cannot take it at once. Further ports are
 * left alone (never acknowledged, so the device does not use them).
 */
#define LOG_MODULE "virtio-console"

#include <kernel/drivers/virtio/virtio.h>
#include <kernel/drivers/virtio/virtio_console.h>
#include <kernel/drivers/wait.h>
#include <kernel/core/cmdline.h>
#include <kernel/core/log.h>
#include <kernel/fs/devfs.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/sync/spinlock.h>
#include <kernel/lib/string.h>

#define F_MULTIPORT   1
#define F_EMERG_WRITE 2
#define CFG_MAX_PORTS 4
#define CFG_EMERG_WR  8

/* Control messages (virtio 1.3, 5.3.6.2): a port id, an event and a value, little endian. */
#define CTL_DEVICE_READY 0
#define CTL_PORT_ADD     1
#define CTL_PORT_READY   3
#define CTL_PORT_OPEN    6
#define CTL_BUFS         8
#define CTL_BUF_SIZE     64             /* a PORT_NAME message carries the name after the header */
#define VPORT_ID         1              /* the one port besides the console that gets a device node */
#define VPORT_MINOR      16

struct ctl_msg {
    uint32_t id;
    uint16_t event, value;
};

#define MAX_CONSOLES 2
#define BUF_SIZE     4096
#define RX_BUFS      8                  /* a console is typed at; */
#define VPORT_RX_BUFS 32                /* a port carries files: 128 KiB, of which a wake-up can bring half */
#define TX_BUFS      8
#define BIG_SIZE     65536u             /* a large write goes in buffers of this size, made for it and freed when sent, */
#define BIG_MIN      (2 * BUF_SIZE)     /* if it is larger than this */
#define BIG_BUFS     2                  /* so many at a time */
#define BIG_TAG      1u                 /* in the cookie of a big buffer */
#define HVC_MAJOR    229

typedef struct hvc {
    virtio_device_t *vdev;
    virtqueue_t *rxq, *txq;
    struct { uint8_t *b; uint32_t len; } full[VPORT_RX_BUFS];   /* received buffers that wait for read(), a ring */
    unsigned nrx, first, nfull;         /* receive buffers in all; the oldest full one, and how many there are */
    uint32_t off;                       /* bytes of the oldest that read() has taken */
    size_t avail;                       /* bytes waiting in all of them */
    unsigned unkicked;                  /* buffers back in the queue that the device has not been told of */
    size_t lowat;                       /* poll() reports input when this many bytes wait (HVC_IOC_RCVLOWAT) */
    uint8_t *tx_free[TX_BUFS];
    unsigned ntx_free;
    unsigned nbig;                      /* big buffers with the device */
    drv_waitq_t rx_wait, tx_wait;
    devfs_char_ops_t ops;
    char name[12];
    /* MULTIPORT, kept with the console port of the device */
    struct hvc *vport;                  /* port 1: queues exist from probe, the node once the device adds the port */
    bool vport_added;
    virtqueue_t *ctl_rxq, *ctl_txq;
    struct ctl_msg *ctl_free[CTL_BUFS];
    unsigned nctl_free;
} hvc_t;

static hvc_t *g_cons[MAX_CONSOLES];
static unsigned g_ncons;

/* Whether a poller should come: what it asked for is there, or as much as may wait here (the host's pieces can be small). */
static bool rx_ready(const hvc_t *c) { return c->avail && (c->avail >= c->lowat || c->nfull >= c->nrx / 2); }

/* Gives buffers back to the device once they are half of the queue. The device is never left without any: what it does not
 * have waits for read(), which brings them here. IRQs off. */
static void rx_refill(hvc_t *c) {
    if (c->unkicked < c->nrx / 2) return;
    c->unkicked = 0;
    vq_kick(c->rxq);
}

static void rx_give(hvc_t *c, uint8_t *b) {
    if (vq_add(c->rxq, &(vq_sg_t){ b, BUF_SIZE }, 0, 1, b) == 0) c->unkicked++;
}

/* Takes what has arrived, and asks for the next interrupt when there can be enough for the reader: a buffer brings
 * at most BUF_SIZE bytes, so fewer completions than these cannot be enough. IRQs off. */
static void rx_pump(hvc_t *c) {
    unsigned want;

    do {
        uint32_t len;
        uint8_t *b;

        while (c->nfull < c->nrx && (b = vq_get_buf(c->rxq, &len))) {
            len = MIN(len, (uint32_t)BUF_SIZE);
            if (!len) { rx_give(c, b); continue; }
            c->full[(c->first + c->nfull) % c->nrx].b = b;
            c->full[(c->first + c->nfull) % c->nrx].len = len;
            c->nfull++;
            c->avail += len;
        }
        rx_refill(c);
        want = 1;
        if (c->avail < c->lowat && c->nfull < c->nrx / 2)
            want = MIN((unsigned)((c->lowat - c->avail + BUF_SIZE - 1) / BUF_SIZE), c->nrx / 2 - c->nfull);
    } while (vq_delay_cb(c->rxq, want) && !vq_broken(c->rxq) && c->nfull < c->nrx);
}

static void rx_done(virtqueue_t *vq) {
    hvc_t *c = vq_priv(vq);
    rx_pump(c);
    if (rx_ready(c)) drv_wake_all(&c->rx_wait);
}

static void tx_collect(hvc_t *c) {
    uint8_t *b;

    while ((b = vq_get_buf(c->txq, NULL))) {
        if ((uintptr_t)b & BIG_TAG) {
            kfree(b - BIG_TAG);
            c->nbig--;
        } else c->tx_free[c->ntx_free++] = b;
    }
}

/* Queues up to BIG_SIZE bytes as one buffer. The host writes every buffer to its socket with a system call of its own, and
 * a queue of small ones holds a third of a file chunk: each reply cost four notifications and two waits. 0 when memory is
 * short or enough of them are out: the small buffers do. IRQs off. */
static size_t tx_big(hvc_t *c, const uint8_t *p, size_t len) {
    uint8_t *b;

    len = MIN(len, (size_t)BIG_SIZE);
    if (len <= BIG_MIN || c->nbig == BIG_BUFS || vq_free(c->txq) <= c->ntx_free || !(b = kmalloc_spare(len))) return 0;
    memcpy(b, p, len);
    if (vq_add(c->txq, &(vq_sg_t){ b, (uint32_t)len }, 1, 0, b + BIG_TAG) != 0) { kfree(b); return 0; }
    c->nbig++;
    return len;
}

static void tx_done(virtqueue_t *vq) {
    hvc_t *c = vq_priv(vq);

    tx_collect(c);
    drv_wake_all(&c->tx_wait);
}

static void console_failed(virtio_device_t *d) {
    hvc_t *c = d->priv;

    if (!c) return;
    drv_wake_all(&c->rx_wait);
    drv_wake_all(&c->tx_wait);
    if (c->vport) {
        drv_wake_all(&c->vport->rx_wait);
        drv_wake_all(&c->vport->tx_wait);
    }
}

static ssize_t hvc_read(void *priv, void *buf, size_t len) {
    hvc_t *c = priv;
    uintptr_t fl = local_irq_save();
    size_t done = 0;
    int rc = 0;

    rx_pump(c);                                                /* also what has arrived without an interrupt */
    while (!c->avail && !vq_broken(c->rxq) && !rc) {
        c->lowat = 1;                                          /* a blocking read takes what comes */
        rx_pump(c);
        if (!c->avail) rc = drv_wait(&c->rx_wait);
    }
    if (!c->avail && !rc) rc = -EIO;                           /* the device failed */
    while (done < len && c->nfull) {
        uint8_t *b = c->full[c->first].b;
        size_t n = MIN(len - done, (size_t)(c->full[c->first].len - c->off));

        memcpy((uint8_t *)buf + done, b + c->off, n);
        done += n;
        c->avail -= n;
        c->off += (uint32_t)n;
        if (c->off < c->full[c->first].len) break;
        c->off = 0;
        c->first = (c->first + 1) % c->nrx;
        c->nfull--;
        rx_give(c, b);
    }
    if (done) rx_pump(c);
    local_irq_restore(fl);
    return done ? (ssize_t)done : rc;
}

static ssize_t hvc_write(void *priv, const void *buf, size_t len) {
    hvc_t *c = priv;
    uintptr_t fl = local_irq_save();
    size_t done = 0;
    int rc = 0;

    while (done < len && !rc) {
        if (vq_broken(c->txq)) { rc = -EIO; break; }
        tx_collect(c);
        for (size_t n; done < len && (n = tx_big(c, (const uint8_t *)buf + done, len - done)); ) done += n;
        while (done < len && c->ntx_free) {                    /* queue as much as there are buffers, then notify once */
            uint8_t *b = c->tx_free[--c->ntx_free];
            size_t n = MIN(len - done, (size_t)BUF_SIZE);
            memcpy(b, (const uint8_t *)buf + done, n);
            if (vq_add(c->txq, &(vq_sg_t){ b, (uint32_t)n }, 1, 0, b) != 0) { c->tx_free[c->ntx_free++] = b; break; }
            done += n;
        }
        vq_kick(c->txq);
        if (done < len) {                                      /* come back when half of the buffers, or all that are needed, are free */
            unsigned need = (unsigned)MIN((len - done + BUF_SIZE - 1) / BUF_SIZE, (size_t)TX_BUFS / 2);

            while (c->ntx_free < need && !vq_broken(c->txq) && !rc) {
                if (!vq_delay_cb(c->txq, need - c->ntx_free)) rc = drv_wait(&c->tx_wait);
                tx_collect(c);
            }
        }
    }
    /* Nobody waits for the rest: the next write collects them. Only without a free buffer may somebody poll for one. */
    if (c->ntx_free) vq_delay_cb(c->txq, 2 * TX_BUFS + 1);
    else if (vq_delay_cb(c->txq, 1)) tx_collect(c);
    local_irq_restore(fl);
    return done ? (ssize_t)done : rc;
}

static int hvc_ioctl(void *priv, uint32_t cmd, void *arg) {
    hvc_t *c = priv;
    uintptr_t fl;

    if (cmd != HVC_IOC_RCVLOWAT) return -ENOTTY;
    fl = local_irq_save();
    c->lowat = MIN(MAX((size_t)(uintptr_t)arg, (size_t)1), (size_t)c->nrx / 2 * BUF_SIZE);
    rx_pump(c);
    local_irq_restore(fl);
    return 0;
}

static size_t hvc_readable(void *priv) { return __atomic_load_n(&((hvc_t *)priv)->avail, __ATOMIC_RELAXED); }

static uint64_t hvc_poll_seq(void *priv) { return __atomic_load_n(&((hvc_t *)priv)->rx_wait.gen, __ATOMIC_RELAXED); }

static uint32_t hvc_poll(void *priv) {
    hvc_t *c = priv;
    uintptr_t fl = local_irq_save();
    uint32_t ev = (rx_ready(c) ? POLLIN : 0) | (c->ntx_free ? POLLOUT : 0);
    local_irq_restore(fl);
    return ev;
}

/* Kernel log through the emergency-write register: one byte per device access, so only for log lines. */
static hvc_t *g_log_console;

static void log_sink(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        uint8_t ch = (uint8_t)s[i];
        virtio_write_config(g_log_console->vdev, CFG_EMERG_WR, &ch, 1);
    }
}

static bool console_requested(const char *name) {
    char word[16];
    for (unsigned i = 0; cmdline_get("console", i, word, sizeof(word)); i++)
        if (strcmp(word, name) == 0) return true;
    return false;
}

/* One port's queues and buffers; rx is queue `rx_index`, tx the next. NULL when the device lacks the queues. */
static hvc_t *port_create(virtio_device_t *d, unsigned rx_index, unsigned nrx) {
    hvc_t *c = kmalloc(sizeof(*c));
    if (!c) return NULL;
    memset(c, 0, sizeof(*c));
    c->vdev = d;
    c->lowat = 1;
    c->rxq = virtio_queue_create(d, rx_index, nrx, rx_done);
    c->txq = virtio_queue_create(d, rx_index + 1, 2 * TX_BUFS, tx_done);
    if (!c->rxq || !c->txq) return NULL;
    c->nrx = MIN(nrx, vq_free(c->rxq));                        /* the device may offer a shorter queue */
    vq_set_priv(c->rxq, c);
    vq_set_priv(c->txq, c);
    for (unsigned i = 0; i < TX_BUFS; i++) {
        uint8_t *b = kmalloc(BUF_SIZE);
        if (!b) return NULL;
        c->tx_free[c->ntx_free++] = b;
    }
    for (unsigned i = 0; i < c->nrx; i++) {
        uint8_t *b = kmalloc(BUF_SIZE);
        if (!b) return NULL;
        vq_add(c->rxq, &(vq_sg_t){ b, BUF_SIZE }, 0, 1, b);
    }
    return c;
}

/* ---- MULTIPORT control queues. Everything here runs with interrupts off. ---- */

static void ctl_send(hvc_t *c, uint32_t id, uint16_t event, uint16_t value) {
    if (!c->nctl_free) return;                                 /* 8 messages are never in flight: one device, two ports */
    struct ctl_msg *m = c->ctl_free[--c->nctl_free];
    *m = (struct ctl_msg){ id, event, value };
    if (vq_add(c->ctl_txq, &(vq_sg_t){ m, sizeof(*m) }, 1, 0, m) != 0) { c->ctl_free[c->nctl_free++] = m; return; }
    vq_kick(c->ctl_txq);
}

static void ctl_tx_done(virtqueue_t *vq) {
    hvc_t *c = vq_priv(vq);
    struct ctl_msg *m;

    while ((m = vq_get_buf(vq, NULL)))
        if (c->nctl_free < CTL_BUFS) c->ctl_free[c->nctl_free++] = m;
}

/* The device says which ports exist. Port 0 is the console that is already /dev/hvcN; port 1 becomes /dev/vportNp1.
 * Both are reported open at once (the device forwards host data only to an open port). Any other port or event is ignored. */
static void ctl_rx_done(virtqueue_t *vq) {
    hvc_t *c = vq_priv(vq);
    uint8_t *b;
    uint32_t len;

    while ((b = vq_get_buf(vq, &len))) {
        struct ctl_msg m;
        if (len >= sizeof(m)) {
            memcpy(&m, b, sizeof(m));
            if (m.event == CTL_PORT_ADD && m.id == 0) {
                ctl_send(c, 0, CTL_PORT_READY, 1);
                ctl_send(c, 0, CTL_PORT_OPEN, 1);               /* with MULTIPORT the console too gets host data only once open */
            } else if (m.event == CTL_PORT_ADD && m.id == VPORT_ID && c->vport && !c->vport_added) {
                hvc_t *p = c->vport;
                if (devfs_register_char(p->name, &p->ops) == 0) {
                    c->vport_added = true;
                    ctl_send(c, VPORT_ID, CTL_PORT_READY, 1);
                    ctl_send(c, VPORT_ID, CTL_PORT_OPEN, 1);
                    LOG_INFO("/dev/%s", p->name);
                }
            }
        }
        vq_add(vq, &(vq_sg_t){ b, CTL_BUF_SIZE }, 0, 1, b);
    }
    vq_kick(vq);
}

/* Control queues and port 1. A failure here leaves a working single-port console. */
static void multiport_setup(hvc_t *c, unsigned index) {
    virtio_device_t *d = c->vdev;
    uint32_t max_ports = 0;

    virtio_read_config(d, CFG_MAX_PORTS, &max_ports, sizeof(max_ports));
    c->ctl_rxq = virtio_queue_create(d, 2, CTL_BUFS, ctl_rx_done);
    c->ctl_txq = virtio_queue_create(d, 3, CTL_BUFS, ctl_tx_done);
    if (!c->ctl_rxq || !c->ctl_txq) { c->ctl_rxq = c->ctl_txq = NULL; return; }
    vq_set_priv(c->ctl_rxq, c);
    vq_set_priv(c->ctl_txq, c);
    for (unsigned i = 0; i < CTL_BUFS; i++) {
        uint8_t *b = kmalloc(CTL_BUF_SIZE);
        struct ctl_msg *m = kmalloc(sizeof(*m));
        if (!b || !m) return;
        vq_add(c->ctl_rxq, &(vq_sg_t){ b, CTL_BUF_SIZE }, 0, 1, b);
        c->ctl_free[c->nctl_free++] = m;
    }
    if (max_ports <= VPORT_ID) return;
    hvc_t *p = port_create(d, 2 * (VPORT_ID + 1), VPORT_RX_BUFS);
    if (!p) return;
    strcpy(p->name, "vport0p1");
    p->name[5] = (char)('0' + index);
    p->ops = (devfs_char_ops_t){ hvc_read, hvc_write, hvc_ioctl, p, (HVC_MAJOR << 8) | (VPORT_MINOR + index), hvc_poll, hvc_poll_seq, NULL, NULL, hvc_readable };
    c->vport = p;
}

static int console_probe(virtio_device_t *d) {
    if (g_ncons == MAX_CONSOLES) return -1;
    hvc_t *c = port_create(d, 0, RX_BUFS);
    if (!c) return -1;

    strcpy(c->name, "hvc0");
    c->name[3] = (char)('0' + g_ncons);
    c->ops = (devfs_char_ops_t){ hvc_read, hvc_write, hvc_ioctl, c, (HVC_MAJOR << 8) | g_ncons, hvc_poll, hvc_poll_seq, NULL, NULL, hvc_readable };
    if (devfs_register_char(c->name, &c->ops) != 0) return -1;
    if (virtio_has(d, F_MULTIPORT)) multiport_setup(c, g_ncons);
    g_cons[g_ncons++] = c;
    d->priv = c;
    virtio_device_ready(d);
    vq_kick(c->rxq);
    if (c->ctl_rxq) {
        uintptr_t fl = local_irq_save();
        vq_kick(c->ctl_rxq);
        if (c->vport) vq_kick(c->vport->rxq);
        ctl_send(c, 0, CTL_DEVICE_READY, 1);                    /* the device answers with a PORT_ADD per port */
        local_irq_restore(fl);
    }

    if (virtio_has(d, F_EMERG_WRITE) && !g_log_console && console_requested(c->name)) {
        g_log_console = c;
        klog_set_sink(log_sink);
    }
    LOG_INFO("/dev/%s%s", c->name, g_log_console == c ? ", kernel log" : "");
    return 0;
}

const virtio_driver_t virtio_console_driver = {
    .name = "virtio-console",
    .id = VIRTIO_ID_CONSOLE,
    .features = VIRTIO_FEATURE(F_EMERG_WRITE) | VIRTIO_FEATURE(F_MULTIPORT),
    .probe = console_probe,
    .failed = console_failed,
};
