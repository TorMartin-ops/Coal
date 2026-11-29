/* Host side of the ext2 user-space harness: stubs for the kernel services the driver and VFS call. */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_img = -1;
static unsigned long g_sectors;
unsigned long g_flushes, g_writes;

int host_disk_open(const char *path, unsigned long *sectors) {
    g_img = open(path, O_RDWR);
    if (g_img < 0) return -1;
    off_t sz = lseek(g_img, 0, SEEK_END);
    g_sectors = (unsigned long)(sz / 512);
    *sectors = g_sectors;
    return 0;
}

int host_disk_rw(unsigned long lba, void *buf, unsigned long nsec, int write) {
    if (lba + nsec > g_sectors) return -1;
    ssize_t r = write ? pwrite(g_img, buf, nsec * 512, (off_t)lba * 512) : pread(g_img, buf, nsec * 512, (off_t)lba * 512);
    if (write) g_writes++;
    return r == (ssize_t)(nsec * 512) ? 0 : -1;
}

int host_disk_flush(void) { g_flushes++; return fsync(g_img); }

void spinlock_init(void *l) { (void)l; }
void spinlock_acquire(void *l) { (void)l; }
void spinlock_release(void *l) { (void)l; }
unsigned long spinlock_acquire_irqsave(void *l) { (void)l; return 0; }
void spinlock_release_irqrestore(void *l, unsigned long f) { (void)l; (void)f; }
void mutex_lock(void *m) { (void)m; }
void mutex_unlock(void *m) { (void)m; }

static void no_block(const char *what) { fprintf(stderr, "harness: unexpected blocking in %s\n", what); abort(); }
void drv_wait_uninterruptible(void *q) { (void)q; no_block("wait"); }
int drv_wait_locked(void *q, void *l) { (void)q; (void)l; no_block("wait_locked"); return 0; }
void drv_wake_all(void *q) { (void)q; }
void drv_wake_queue(void *q) { (void)q; }
void yield(void) { no_block("yield"); }

void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }
size_t buddy_total_pages(unsigned z) { (void)z; return 1u << 20; }
size_t buddy_free_pages_count(unsigned z) { (void)z; return 1u << 20; }

void klog(int level, const char *module, const char *fmt, ...) {
    va_list ap;
    fprintf(stderr, "[%d %s] ", level, module ? module : "");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

unsigned wall_seconds(void) { return 1767225600u; }
unsigned long long clock_realtime_ns(void) { return 1767225600ull * 1000000000ull; }
