/** @file fs_init.h - bring up the file system layer */
#ifndef FS_INIT_H
#define FS_INIT_H

/**
 * Initialise the VFS, register the FAT, devfs and procfs drivers, mount the
 * root disk on / and devfs and procfs on /dev and /proc. The root disk is
 * the virtio disk "vda" if there is one, else "hda", unless the command line says root=/dev/<name>; rootfstype=ext2|fat
 * picks the driver, else the superblock decides.
 * Returns 0 or a negative errno (only a failed root mount is fatal).
 */
int fs_init(void);

/** Starts the thread that flushes cached file system changes to disk periodically.
 *  Call after init exists: init must keep pid 1. */
void fs_start_flusher(void);

/** Wakes that thread now: much waits for the disk. Does nothing without the thread (coal.flush=0). */
void fs_flush_soon(void);

/**
 * Makes an additional disk (hda..hdd, vda..vdd) reachable for mounting; the root
 * disk is always attached. Returns 0 or -ENODEV when there is no such drive.
 */
int fs_attach_disk(const char *name);

/** The attached disk of that name, or NULL. */
struct disk;
struct disk *fs_disk(const char *name);

#endif
