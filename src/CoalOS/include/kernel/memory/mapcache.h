/**
 * @file mapcache.h
 * @brief Page cache of regular files: the frames behind file mappings.
 *
 * Every inode that is mapped has a pcache: its pages (one frame each, filled from the file system by an ordinary read
 * of the file) are shared by every mapping of the file, by exec and by the processes that inherited them. A page
 * table entry holds one reference of the frame and the cache one; the cache's reference stays until the inode goes,
 * the page is truncated away or memory runs short (mc_shrink).
 *
 * MAP_PRIVATE mappings map a cache page read-only and copy it on the first write. MAP_SHARED mappings map it
 * read-only too; the first write fault of a writable one makes it writable and marks it dirty. A dirty page that is
 * still mapped stays dirty (its writes cannot be seen), so it is written again at every flush; a page nobody maps any
 * more is clean once written. Flushes happen before any read or write of the file, at msync and munmap, at sync and
 * by the flusher thread.
 *
 * A pcache keeps the file open (read-only, and read-write while a writable shared mapping exists) as long as a
 * mapping of it exists, which also keeps the inode alive; the flusher closes idle ones. A file that has no name any more is
 * closed as soon as its last mapping goes (munmap, exit, execve: mc_close_unlinked), so that its space is free then.
 */
#ifndef KERNEL_MEMORY_MAPCACHE_H
#define KERNEL_MEMORY_MAPCACHE_H

#include <kernel/core/types.h>

struct inode;
struct file;
struct path;

/** A mapping of the inode is about to be created: opens the file for the cache if needed (read-write if `writable`) and
 *  counts the mapping. 0 or -errno. Balanced by mc_map_put. */
int mc_attach(struct inode *ino, const struct path *path, bool writable);
/** One more / one fewer VMA maps the inode (a VMA copy by fork or split; its removal). Never sleeps. */
void mc_map_get(struct inode *ino);
void mc_map_put(struct inode *ino);

/** The frame of page `idx` of the file with a reference for the caller (to be owned by a page table entry or put), reading
 *  it in if needed. -EFAULT when the page lies wholly beyond the end of the file (SIGBUS), -ENOMEM, or a read error. */
int mc_get_page(struct inode *ino, uint64_t idx, uintptr_t *phys);
/** The frame of page idx only if it is cached already (a reference for the caller). 0 or -ENOENT. Never sleeps. */
int mc_peek_page(struct inode *ino, uint64_t idx, uintptr_t *phys);
/** The page was made writable in a shared mapping. */
void mc_mark_dirty(struct inode *ino, uint64_t idx);

/** Write the dirty pages of the inode back. */
void mc_flush(struct inode *ino);
/** Flush every inode with dirty pages (sync, flusher). */
void mc_flush_all(void);
/** Flusher: close the files of caches that nothing maps any more and that hold no dirty page. */
void mc_close_idle(void);
/** The file is about to be read or written through the file system: its dirty mapped pages go first. */
void mc_before_io(struct file *f);
/** Whether mc_before_io() would have anything to write. */
bool mc_has_dirty(const struct inode *ino);
/** The file system has written [pos, pos+n): cached pages that overlap take the new contents. */
void mc_after_write(struct file *f, uint64_t pos, int64_t n);
/** The file is now `size` bytes long: pages beyond are dropped, the tail of the last one is zeroed. */
void mc_truncate(struct inode *ino, uint64_t size);
/** Closes the cache's files of ino if nothing maps it (an unlinked file must not stay open for the cache). The caller holds a reference of ino. */
void mc_close_inode(struct inode *ino);
/** Closes the cache's files of every unlinked file that nothing maps any more, so that its space is free when munmap, exit
 *  or execve returns. Does nothing unless a last mapping of an unlinked file went since the last call (one flag). May sleep:
 *  call it holding no locks, after the address space change. */
void mc_close_unlinked(void);
struct vma_struct;
/** The VMA (already counted by mc_attach or mc_map_get) is on / off the list of mappings of its file. Never sleeps. */
void mc_rmap_add(struct inode *ino, struct vma_struct *v);
void mc_rmap_del(struct inode *ino, struct vma_struct *v);
/** The frame the cache holds for page idx, or 0; no reference taken (compare only). */
uintptr_t mc_page_phys(struct inode *ino, uint64_t idx);
/** The inode is being freed. */
void mc_free(struct inode *ino);
/** Free up to `want` clean pages that no page table maps; returns how many. */
size_t mc_shrink(size_t want);

/** Statistics: cached pages in total. */
size_t mc_pages(void);

#endif
