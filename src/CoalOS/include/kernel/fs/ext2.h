/**
 * @file ext2.h
 * @brief ext2 file system driver (revision 0 and 1, block sizes 1-4 KiB, no journal).
 */
#ifndef KERNEL_FS_EXT2_H
#define KERNEL_FS_EXT2_H

#include <kernel/core/types.h>
#include <kernel/drivers/storage/disk.h>

/** Registers the "ext2" driver. */
int ext2_init(void);

/** True when the disk holds an ext2 superblock. */
bool ext2_probe(disk_t *disk);

#endif
