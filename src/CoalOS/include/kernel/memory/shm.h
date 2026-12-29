/**
 * @file shm.h
 * @brief System V shared memory: the hooks of the address space code (kernel/memory/shm.c has the system calls).
 *
 * A segment is an unnamed tmpfs file that the segment table keeps open; attaching it maps the file shared. shm_nattch counts
 * the VMAs of the segment, as on Linux: a fork adds the child's, and munmap, execve and exit take them away.
 */
#ifndef KERNEL_MEMORY_SHM_H
#define KERNEL_MEMORY_SHM_H

struct inode;

/** A VMA with VM_SYSVSHM was copied (fork, split) / goes away. Called with the address space lock held; never sleeps. */
void shm_vma_open(const struct inode *ino);
void shm_vma_close(const struct inode *ino);

/** Frees the removed segments whose last attachment went since the last call (one flag). May sleep: call it holding no
 *  locks, after the address space change and before mc_close_unlinked(). */
void shm_reap(void);

#endif
