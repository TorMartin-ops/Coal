/**
 * @file tmpfs.h
 * @brief tmpfs: a memory file system with the full set of Linux file types.
 */
#ifndef KERNEL_FS_TMPFS_H
#define KERNEL_FS_TMPFS_H

#include <kernel/fs/vfs/vfs.h>

/** Registers the "tmpfs" driver. */
int tmpfs_init(void);

#endif
