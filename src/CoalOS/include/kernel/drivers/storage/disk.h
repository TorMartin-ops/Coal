/**
 * @file disk.h
 * @brief Logical disk: a block device plus its MBR partition table.
 *
 * All functions return BLOCK_ERR_* codes (0 on success).
 */
#ifndef DISK_H
#define DISK_H

#include <kernel/drivers/storage/block_device.h>

#define MAX_PARTITIONS_PER_DISK 4 /* MBR primary partitions */

typedef struct partition {
    bool     is_valid;
    uint8_t  type;
    uint64_t start_lba;     /* absolute sector on the disk */
    uint64_t total_sectors;
} partition_t;

typedef struct disk {
    block_device_t blk_dev;
    bool           initialized;
    bool           has_mbr;
    partition_t    partitions[MAX_PARTITIONS_PER_DISK];
} disk_t;

/** Probes the named drive ("hda".."hdd" ATA, "sda".. AHCI, "vda".. virtio, "ram") and reads its partition table;
 * a name with a digit 1..4 at the end ("sda1") is that primary MBR partition. */
int disk_init(disk_t *disk, const char *device_name);

/** Finds the disk whose MBR signature is disk_id among vdX, sdX and hdX; out becomes the name of its partition `part`
 * (1..4), e.g. "sda1" (root=PARTUUID=xxxxxxxx-0N, as on Linux). */
bool disk_find_partuuid(uint32_t disk_id, unsigned part, char out[5]);

/** Whole-disk sector access (absolute LBA, partitions are ignored). */
int disk_read_raw_sectors(disk_t *disk, uint64_t lba, void *buffer, size_t count);
int disk_write_raw_sectors(disk_t *disk, uint64_t lba, const void *buffer, size_t count);

/** Scatter/gather variant: one command for the sectors of all segments (see block_device_rw). */
int disk_rw_sg(disk_t *disk, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write);

/** disk_rw_sg() without the wait: the transfer joins batch b (see blk_batch_t); disk_batch_wait() waits for all of them. */
int disk_batch_add(disk_t *disk, blk_batch_t *b, uint64_t lba, const blk_seg_t *segs, unsigned nseg, bool write);
int disk_batch_wait(disk_t *disk, blk_batch_t *b);

/** Flushes the drive's write cache. */
int disk_flush(disk_t *disk);

#endif /* DISK_H */
