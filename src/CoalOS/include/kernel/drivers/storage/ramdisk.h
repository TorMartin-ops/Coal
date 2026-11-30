#ifndef KERNEL_DRIVERS_STORAGE_RAMDISK_H
#define KERNEL_DRIVERS_STORAGE_RAMDISK_H

#include <kernel/drivers/storage/block_device.h>

/** Attaches device "ram", the boot module. BLOCK_ERR_NO_DEV when the loader gave none. */
int ramdisk_attach(const char *name, block_device_t *dev);

#endif
