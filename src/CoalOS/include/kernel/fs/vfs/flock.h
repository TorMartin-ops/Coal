/**
 * @file flock.h
 * @brief File locks: flock(2), POSIX record locks (F_SETLK) and open file description locks (F_OFD_SETLK).
 *
 * Every lock is an entry on its inode's list. flock locks belong to an open file description, OFD locks too,
 * POSIX locks to the file table of the locking process. A conflicting request sleeps, or fails with EAGAIN
 * when it must not wait; a cycle of waiting POSIX lockers is refused with EDEADLK.
 */
#ifndef VFS_FLOCK_H
#define VFS_FLOCK_H

#include <kernel/fs/vfs/vfs.h>

struct files_struct;

#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8

#define F_RDLCK 0
#define F_WRLCK 1
#define F_UNLCK 2

struct flock64 {
    int16_t  l_type, l_whence;
    int64_t  l_start, l_len;
    int32_t  l_pid;
};

int  locks_flock(file_t *f, int op);
/** cmd: F_GETLK/F_SETLK/F_SETLKW or their F_OFD_ forms. fl is the kernel copy; F_GETLK rewrites it. */
int  locks_fcntl(file_t *f, struct files_struct *owner, unsigned cmd, struct flock64 *fl);
void locks_release_file(file_t *f);                         /* the description is closed: its flock and OFD locks go */
void locks_release_posix(struct files_struct *owner, file_t *f);   /* a descriptor of f was closed by this table */

#endif
