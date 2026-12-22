/**
 * @file virtqueue.c
 * @brief Split virtqueues: descriptor chains, kick suppression (flags or event index), completion.
 */
#define LOG_MODULE "virtqueue"

#include "virtqueue.h"
#include <kernel/core/log.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/lib/barrier.h>
#include <kernel/memory/dma.h>
#include <kernel/lib/string.h>
#include <kernel/memory/kmalloc.h>

#define used_event(vq)  ((vq)->avail->ring[(vq)->num])
#define avail_event(vq) (*(volatile uint16_t *)&(vq)->used->ring[(vq)->num])

/* True if the device, last told about `old`, has to hear that the index moved to `new_idx` (virtio 1.3, 2.7.10). */
static inline bool need_event(uint16_t event, uint16_t new_idx, uint16_t old) {
    return (uint16_t)(new_idx - event - 1) < (uint16_t)(new_idx - old);
}

static size_t ring_bytes(unsigned num, size_t *avail_off, size_t *used_off) {
    size_t desc = sizeof(struct vring_desc) * num;
    size_t avail = ALIGN_UP(desc + 4 + 2 * num + 2, 4);
    *avail_off = desc;
    *used_off = avail;
    return avail + 4 + sizeof(struct vring_used_elem) * num + 2;
}

virtqueue_t *virtio_queue_create(virtio_device_t *d, unsigned index, unsigned max_size, void (*cb)(virtqueue_t *)) {
    unsigned max = d->ops->queue_max(d, index);
    if (!max || index >= VIRTIO_MAX_QUEUES || d->vqs[index]) return NULL;

    unsigned num = 1;
    while (num * 2 <= MIN(max, max_size)) num *= 2;     /* the largest power of two both sides allow */

    virtqueue_t *vq = kmalloc(sizeof(*vq));
    if (!vq) return NULL;
    memset(vq, 0, sizeof(*vq));
    vq->slot = kmalloc(sizeof(struct vq_slot) * num);
    size_t avail_off, used_off, size = ring_bytes(num, &avail_off, &used_off);
    uintptr_t phys;
    uint8_t *mem = dma_alloc_coherent(size, &phys);
    if (!vq->slot || !mem) {
        kfree(vq->slot);
        dma_free_coherent(mem);
        kfree(vq);
        return NULL;
    }
    vq->vdev = d;
    vq->index = index;
    vq->num = num;
    vq->cb = cb;
    vq->desc = (volatile struct vring_desc *)mem;
    vq->avail = (volatile struct vring_avail *)(mem + avail_off);
    vq->used = (volatile struct vring_used *)(mem + used_off);
    vq->desc_phys = phys;
    vq->avail_phys = phys + avail_off;
    vq->used_phys = phys + used_off;
    vq->event_idx = virtio_has(d, VIRTIO_F_EVENT_IDX);
    vq->nfree = (uint16_t)num;
    memset(vq->slot, 0, sizeof(struct vq_slot) * num);
    for (unsigned i = 0; i < num; i++) vq->slot[i].next = (uint16_t)(i + 1);

    if (d->ops->queue_enable(d, vq) != 0) {
        kfree(vq->slot);
        dma_free_coherent(mem);
        kfree(vq);
        return NULL;
    }
    d->vqs[index] = vq;
    if (index >= d->nvqs) d->nvqs = index + 1;
    return vq;
}

int vq_add(virtqueue_t *vq, const vq_sg_t *sg, unsigned nout, unsigned nin, void *cookie) {
    unsigned n = nout + nin;
    if (vq->broken) return -EIO;
    if (!n || n > vq->nfree) return -ENOSPC;
#ifdef COAL_DEBUG_KERNEL
    for (unsigned k = 0; k < n; k++)                    /* what the device model rejects: empty or unreachable buffers */
        if (!sg[k].len || !dma_reachable(sg[k].addr, sg[k].len)) {
            LOG_ERROR("virtqueue: buffer %u of %u is empty or not direct mapped (%p, %u bytes)", k, n, sg[k].addr, (unsigned)sg[k].len);
            return -EFAULT;
        }
#endif

    uint16_t head = vq->free_head, i = head;
    uint32_t in_len = 0;
    for (unsigned k = 0; k < n; k++) {
        volatile struct vring_desc *d = &vq->desc[i];
        struct vq_slot *s = &vq->slot[i];
        d->addr = dma_phys(sg[k].addr);
        d->len = sg[k].len;
        d->flags = (uint16_t)((k >= nout ? VRING_DESC_F_WRITE : 0) | (k + 1 < n ? VRING_DESC_F_NEXT : 0));
        if (k >= nout) in_len += sg[k].len;
        if (k + 1 < n) d->next = s->next;
        if (k + 1 < n) i = s->next;
    }
    vq->free_head = vq->slot[i].next;
    vq->nfree = (uint16_t)(vq->nfree - n);
    vq->slot[head] = (struct vq_slot){ cookie, in_len, vq->slot[head].next, (uint16_t)n, true };
    vq->nbusy++;

    vq->avail->ring[vq->avail_idx & (vq->num - 1)] = head;
    vq->avail_idx++;
    return 0;
}

void vq_kick(virtqueue_t *vq) {
    if (vq->broken) return;
    uint16_t old = vq->kicked_idx, now = vq->avail_idx;
    if (old == now) return;
    wmb();                                  /* ring entries and descriptors before the index */
    vq->avail->idx = now;
    vq->kicked_idx = now;
    mb();                                   /* the index before the device's "do not notify" state is read */
    bool notify = vq->event_idx ? need_event(avail_event(vq), now, old)
                                : !(vq->used->flags & VRING_USED_F_NO_NOTIFY);
    if (notify) vq->vdev->ops->notify(vq->vdev, vq);
}

bool vq_pending(const virtqueue_t *vq) {
    return vq->last_used != vq->used->idx;
}

bool vq_broken(const virtqueue_t *vq) { return vq->broken; }

/* The device is not to be believed any more: it is reset, so it cannot write to memory the driver takes back. */
static void *vq_fail(virtqueue_t *vq, const char *why) {
    virtio_device_fail(vq->vdev, why);
    return NULL;
}

void *vq_get_buf(virtqueue_t *vq, uint32_t *len) {
    if (vq->broken || !vq_pending(vq)) return NULL;
    rmb();                                  /* the index before the element it covers */
    if ((uint16_t)(vq->used->idx - vq->last_used) > vq->nbusy) return vq_fail(vq, "more completions than buffers");
    volatile struct vring_used_elem *e = &vq->used->ring[vq->last_used & (vq->num - 1)];
    uint32_t id = e->id, written = e->len;  /* the device can change the ring under us: read each field once */
    if (id >= vq->num || !vq->slot[id].busy) return vq_fail(vq, "completion for a buffer it does not hold");
    struct vq_slot *s = &vq->slot[id];
    if (s->in_len && written > s->in_len) return vq_fail(vq, "more bytes than the buffer holds");
    if (len) *len = s->in_len ? written : 0;
    vq->last_used++;
    if (vq->event_idx) {
        used_event(vq) = vq->last_used;     /* interrupt for the next completion */
        mb();                               /* the event index before the used index is read again: else a completion is missed */
    }

    void *cookie = s->cookie;
    uint16_t last = (uint16_t)id;
    for (unsigned k = 1; k < s->chain; k++) last = vq->slot[last].next;
    vq->slot[last].next = vq->free_head;
    vq->free_head = (uint16_t)id;
    vq->nfree = (uint16_t)(vq->nfree + s->chain);
    s->busy = false;
    vq->nbusy--;
    return cookie;
}

unsigned vq_free(const virtqueue_t *vq) { return vq->nfree; }

void vq_disable_cb(virtqueue_t *vq) {
    if (!vq->event_idx) vq->avail->flags |= VRING_AVAIL_F_NO_INTERRUPT;
}

bool vq_enable_cb(virtqueue_t *vq) {
    if (vq->event_idx) used_event(vq) = vq->last_used;
    else vq->avail->flags &= (uint16_t)~VRING_AVAIL_F_NO_INTERRUPT;
    mb();                                   /* publish the setting before looking for work that slipped in */
    return vq_pending(vq);
}

bool vq_delay_cb(virtqueue_t *vq, unsigned n) {
    if (vq->event_idx) used_event(vq) = (uint16_t)(vq->last_used + n - 1);
    mb();                                   /* as in vq_enable_cb */
    return (uint16_t)(vq->used->idx - vq->last_used) >= n;
}

void vq_set_priv(virtqueue_t *vq, void *priv) { vq->priv = priv; }
void *vq_priv(const virtqueue_t *vq) { return vq->priv; }
virtio_device_t *vq_device(const virtqueue_t *vq) { return vq->vdev; }

void vq_log_state(const virtqueue_t *vq) {
    LOG_ERROR("vq: avail_idx %u kicked %u last_used %u used->idx %u busy %u free %u broken %d | device avail_event %u, driver used_event %u",
              vq->avail_idx, vq->kicked_idx, vq->last_used, vq->used->idx, vq->nbusy, vq->nfree, vq->broken, avail_event(vq), used_event(vq));
}
