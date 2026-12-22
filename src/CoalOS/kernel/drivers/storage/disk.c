/**
 * @file disk.c
 * @brief Logical disk layer: wraps the block device and parses the MBR.
 */
#include <kernel/drivers/storage/disk.h>
#include <kernel/fs/vfs/cachestat.h>
#include <kernel/drivers/storage/ramdisk.h>
#include <kernel/drivers/virtio/virtio_blk.h>
#include <kernel/drivers/storage/ahci.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/lib/string.h>

typedef struct __attribute__((packed)) {
    uint8_t  boot_indicator;
    uint8_t  chs_start[3];
    uint8_t  type;
    uint8_t  chs_end[3];
    uint32_t start_lba;
    uint32_t total_sectors;
} mbr_entry_t;

#define MBR_TABLE_OFFSET 446
#define MBR_SIGNATURE    0xAA55

/** Fills disk->partitions from sector 0; leaves them invalid when there is no MBR. */
static void parse_mbr(disk_t *disk) {
    uint8_t *sector = kmalloc(disk->blk_dev.sector_size);
    if (!sector) return;

    if (disk_read_raw_sectors(disk, 0, sector, 1) == BLOCK_ERR_OK &&
        (uint16_t)(sector[510] | (sector[511] << 8)) == MBR_SIGNATURE) {
        const mbr_entry_t *entries = (const mbr_entry_t *)(sector + MBR_TABLE_OFFSET);
        uint64_t disk_sectors = disk->blk_dev.total_sectors;
        disk->has_mbr = true;
        for (int i = 0; i < MAX_PARTITIONS_PER_DISK; i++) {
            mbr_entry_t e;
            memcpy(&e, &entries[i], sizeof(e)); /* the table is not naturally aligned */
            partition_t *p = &disk->partitions[i];
            p->is_valid = e.type != 0 && e.total_sectors != 0 &&
                          e.start_lba < disk_sectors &&
                          e.total_sectors <= disk_sectors - e.start_lba;
            p->type = e.type;
            p->start_lba = e.start_lba;
            p->total_sectors = e.total_sectors;
        }
    }
    kfree(sector);
}

/* A whole disk by name: ram, vdX (virtio), sdX (AHCI), hdX (ATA). */
static int whole_attach(const char *name, block_device_t *dev) {
    switch (name[0]) {
    case 'r': return ramdisk_attach(name, dev);
    case 'v': return virtio_blk_attach(name, dev);
    case 's': return ahci_attach(name, dev);
    default:  return block_device_init(name, dev);
    }
}

/* Whole disks that partitions sit on, attached once each and kept for good (the partitions point at them). */
#define MAX_PARENTS 8
static struct { char name[4]; block_device_t dev; int rc; } g_parents[MAX_PARENTS];
static unsigned g_nparents;

static block_device_t *parent_get(const char *name) {
    for (unsigned i = 0; i < g_nparents; i++)
        if (strcmp(g_parents[i].name, name) == 0) return g_parents[i].rc == BLOCK_ERR_OK ? &g_parents[i].dev : NULL;
    if (g_nparents == MAX_PARENTS || strlen(name) != 3) return NULL;
    unsigned i = g_nparents++;
    strcpy(g_parents[i].name, name);
    g_parents[i].rc = whole_attach(g_parents[i].name, &g_parents[i].dev);
    return g_parents[i].rc == BLOCK_ERR_OK ? &g_parents[i].dev : NULL;
}

/* Sector 0 of a whole disk if it holds an MBR (into a heap buffer the caller frees), else NULL. */
static uint8_t *read_mbr(block_device_t *dev) {
    uint8_t *sector = kmalloc(dev->sector_size);

    if (sector && block_device_read(dev, 0, sector, 1) == BLOCK_ERR_OK &&
        (uint16_t)(sector[510] | (sector[511] << 8)) == MBR_SIGNATURE)
        return sector;
    kfree(sector);
    return NULL;
}

struct part_priv { block_device_t *parent; uint64_t start; };

static int part_rw(block_device_t *dev, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write) {
    struct part_priv *pp = dev->priv;
    return block_device_rw(pp->parent, pp->start + lba, segs, nseg, write);
}

static int part_flush(block_device_t *dev) {
    return block_device_flush(((struct part_priv *)dev->priv)->parent);
}

static int part_start(block_device_t *dev, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write, void **tok) {
    struct part_priv *pp = dev->priv;

    *tok = NULL;
    if (!pp->parent->ops->start) return block_device_rw(pp->parent, pp->start + lba, segs, nseg, write);
    return pp->parent->ops->start(pp->parent, pp->start + lba, segs, nseg, write, tok);
}

static int part_finish(block_device_t *dev, void *tok) {
    struct part_priv *pp = dev->priv;
    return pp->parent->ops->finish(pp->parent, tok);
}

static const blk_ops_t part_ops = { .rw = part_rw, .flush = part_flush, .start = part_start, .finish = part_finish };

/* "sda1": primary partition 1..4 of the MBR of sda, as a block device of its own. */
static int partition_attach(const char *name, block_device_t *dev) {
    char base[4];
    unsigned idx = (unsigned)(name[3] - '1');

    if (strlen(name) != 4 || idx > 3) return BLOCK_ERR_PARAMS;
    memcpy(base, name, 3);
    base[3] = 0;
    block_device_t *parent = parent_get(base);
    if (!parent) return BLOCK_ERR_NO_DEV;
    uint8_t *mbr = read_mbr(parent);
    if (!mbr) return BLOCK_ERR_NO_DEV;
    mbr_entry_t e;
    memcpy(&e, mbr + MBR_TABLE_OFFSET + idx * sizeof(e), sizeof(e));
    kfree(mbr);
    if (!e.type || !e.total_sectors || e.start_lba >= parent->total_sectors ||
        e.total_sectors > parent->total_sectors - e.start_lba)
        return BLOCK_ERR_NO_DEV;
    struct part_priv *pp = kmalloc(sizeof(*pp));
    if (!pp) return BLOCK_ERR_NO_DEV;
    pp->parent = parent;
    pp->start = e.start_lba;
    memset(dev, 0, sizeof(*dev));
    dev->ops = &part_ops;
    dev->priv = pp;
    dev->device_name = name;
    dev->sector_size = parent->sector_size;
    dev->total_sectors = e.total_sectors;
    dev->lba48_supported = parent->lba48_supported;
    dev->initialized = true;
    return BLOCK_ERR_OK;
}

bool disk_find_partuuid(uint32_t disk_id, unsigned part, char out[5]) {
    static const char *const names[] = { "vda", "vdb", "sda", "sdb", "sdc", "sdd", "hda", "hdb", "hdc", "hdd" };

    if (part < 1 || part > 4) return false;
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        block_device_t *dev = parent_get(names[i]);
        uint8_t *mbr = dev ? read_mbr(dev) : NULL;
        if (!mbr) continue;
        uint32_t id;
        memcpy(&id, mbr + 440, 4);                          /* the disk signature */
        kfree(mbr);
        if (id != disk_id) continue;
        memcpy(out, names[i], 3);
        out[3] = (char)('0' + part);
        out[4] = 0;
        return true;
    }
    return false;
}

int disk_init(disk_t *disk, const char *device_name) {
    if (!disk || !device_name) return BLOCK_ERR_PARAMS;

    memset(disk, 0, sizeof(*disk));
    size_t len = strlen(device_name);
    bool part = len == 4 && device_name[3] >= '1' && device_name[3] <= '4';
    int r = part ? partition_attach(device_name, &disk->blk_dev) : whole_attach(device_name, &disk->blk_dev);
    if (r != BLOCK_ERR_OK) return r;

    disk->initialized = true;
    if (!part) parse_mbr(disk);
    return BLOCK_ERR_OK;
}

int disk_read_raw_sectors(disk_t *disk, uint64_t lba, void *buffer, size_t count) {
    if (!disk || !disk->initialized) return BLOCK_ERR_PARAMS;
    return block_device_read(&disk->blk_dev, lba, buffer, count);
}

int disk_write_raw_sectors(disk_t *disk, uint64_t lba, const void *buffer, size_t count) {
    if (!disk || !disk->initialized) return BLOCK_ERR_PARAMS;
    return block_device_write(&disk->blk_dev, lba, buffer, count);
}

struct diskstat g_ds;

static void count_command(const blk_seg_t *segs, unsigned nseg, bool write) {
    uint64_t sectors = 0;

    for (unsigned i = 0; i < nseg; i++) sectors += segs[i].sectors;
    __atomic_add_fetch(write ? &g_ds.writes : &g_ds.reads, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(write ? &g_ds.write_sectors : &g_ds.read_sectors, sectors, __ATOMIC_RELAXED);
}

int disk_rw_sg(disk_t *disk, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write) {
    if (!disk || !disk->initialized) return BLOCK_ERR_PARAMS;
    count_command(segs, nseg, write);
    return block_device_rw(&disk->blk_dev, lba, segs, nseg, write);
}

int disk_batch_add(disk_t *disk, blk_batch_t *b, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write) {
    if (!disk || !disk->initialized) { if (!b->rc) b->rc = BLOCK_ERR_PARAMS; return BLOCK_ERR_PARAMS; }
    count_command(segs, nseg, write);
    return blk_batch_add(b, &disk->blk_dev, lba, segs, nseg, write);
}

int disk_batch_wait(disk_t *disk, blk_batch_t *b) {
    (void)disk;
    return blk_batch_wait(b);
}

int disk_flush(disk_t *disk) {
    if (!disk || !disk->initialized) return BLOCK_ERR_PARAMS;
    return block_device_flush(&disk->blk_dev);
}
