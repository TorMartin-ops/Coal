/**
 * @file ramdisk.c
 * @brief A disk in RAM: the boot module (qemu -initrd), served as device "ram". No host block layer is involved, so
 *        its timing is a function of the guest's instructions alone (deterministic record/replay).
 */
#define LOG_MODULE "ram"
#include <kernel/core/boot_info.h>
#include <kernel/core/log.h>
#include <kernel/drivers/storage/block_device.h>
#include <kernel/drivers/storage/ramdisk.h>
#include <kernel/lib/string.h>
#include <kernel/memory/paging.h>

#define SECTOR 512u

static int ram_rw(block_device_t *dev, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write) {
    uint8_t *base = dev->priv;

    for (unsigned i = 0; i < nseg; i++) {
        size_t len = (size_t)segs[i].sectors * SECTOR;

        if (write) memcpy(base + lba * SECTOR, segs[i].buf, len);
        else memcpy(segs[i].buf, base + lba * SECTOR, len);
        lba += segs[i].sectors;
    }
    return BLOCK_ERR_OK;
}

static int ram_flush(block_device_t *dev) { (void)dev; return BLOCK_ERR_OK; }

static const blk_ops_t ram_ops = { .rw = ram_rw, .flush = ram_flush };

int ramdisk_attach(const char *name, block_device_t *dev) {
    uintptr_t start;
    size_t size;

    if (strcmp(name, "ram") != 0) return BLOCK_ERR_PARAMS;
    if (!boot_info_initrd(&start, &size)) return BLOCK_ERR_NO_DEV;
    memset(dev, 0, sizeof(*dev));
    dev->ops = &ram_ops;
    dev->priv = phys_to_virt(start);
    dev->device_name = name;
    dev->sector_size = SECTOR;
    dev->total_sectors = size / SECTOR;
    dev->initialized = true;
    LOG_INFO("ram: %u sectors", (uint32_t)dev->total_sectors);
    return BLOCK_ERR_OK;
}
