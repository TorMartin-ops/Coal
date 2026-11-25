/**
 * @file pipe.h
 * @brief Pipes, named pipes and the pipe driver used by socketpair-like objects.
 */
#ifndef VFS_PIPE_H
#define VFS_PIPE_H

#include <kernel/fs/vfs/vfs.h>

/** Opens the FIFO inode (blocking until the other end shows up unless O_NONBLOCK); fills v. */
int  pipe_fifo_open(struct inode *i, int flags, vnode_t *v);

#endif
