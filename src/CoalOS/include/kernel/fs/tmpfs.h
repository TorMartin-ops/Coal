/**
 * @file tmpfs.h
 * @brief tmpfs: a memory file system with the full set of Linux file types.
 */
#ifndef KERNEL_FS_TMPFS_H
#define KERNEL_FS_TMPFS_H

#include <kernel/fs/vfs/vfs.h>

/** Registers the "tmpfs" driver. */
int tmpfs_init(void);

/* Lazy files of a context mount (ctxfs.c <-> tmpfs.c). */
int  tmpfs_lazy_mark(struct inode *i, uint32_t token, int64_t size);
void tmpfs_lazy_clear(struct inode *i);
int  tmpfs_lazy_fill(struct inode *i, uint64_t off, const void *data, size_t len);
void tmpfs_lazy_finish(struct inode *i, int err);       /* err 0: complete; wakes nobody, the caller wakes the openers */
bool tmpfs_lazy_waiting(struct inode *i);
int  ctxfs_fetch(struct inode *i, uint32_t token, volatile uint8_t *state, volatile int *err);
void ctxfs_forget(uint32_t token);
int  ctxfs_init(void);

#endif
