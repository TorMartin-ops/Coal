/* Host side of the ext2 user-space harness: stubs for the kernel services the driver and VFS call. */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_img = -1;
static unsigned long g_sectors;
unsigned long g_flushes, g_writes;

/* Write log in the format of QEMU's blklogwrites: a super sector, then per event one entry sector (sector, nr_sectors, flags, extra data length) and nr_sectors of data. */
static FILE *g_log;
static unsigned long long g_log_entries;

static void log_put(unsigned long long sector, unsigned long long nsec, unsigned long long flags, const void *data) {
    unsigned long long sup[3] = { 0x6a736677736872ull, 1, ++g_log_entries };
    unsigned char pad[512] = { 0 };
    unsigned sz = 512, fl = (unsigned)flags, extra = 0;

    fseek(g_log, 0, SEEK_END);
    memcpy(pad, &sector, 8);
    memcpy(pad + 8, &nsec, 8);
    memcpy(pad + 16, &fl, 4);
    memcpy(pad + 20, &extra, 4);
    fwrite(pad, 1, 512, g_log);
    if (data) fwrite(data, 1, nsec * 512, g_log);
    memset(pad, 0, sizeof pad);
    memcpy(pad, sup, sizeof sup);
    memcpy(pad + 24, &sz, 4);
    fseek(g_log, 0, SEEK_SET);
    fwrite(pad, 1, 512, g_log);
    fflush(g_log);
}

unsigned long long host_log_count(void) { return g_log_entries; }

void host_log_open(const char *path) {
    g_log = fopen(path, "w+b");
    if (!g_log) { perror(path); exit(1); }
    unsigned char pad[512] = { 0 };
    unsigned long long sup[3] = { 0x6a736677736872ull, 1, 0 };
    unsigned sz = 512;
    memcpy(pad, sup, sizeof sup);
    memcpy(pad + 24, &sz, 4);
    fwrite(pad, 1, 512, g_log);
}

int host_disk_open(const char *path, unsigned long *sectors) {
    g_img = open(path, O_RDWR);
    if (g_img < 0) return -1;
    off_t sz = lseek(g_img, 0, SEEK_END);
    g_sectors = (unsigned long)(sz / 512);
    *sectors = g_sectors;
    return 0;
}

unsigned long g_reads;                  /* read commands, for tests that count them */

int host_disk_rw(unsigned long lba, void *buf, unsigned long nsec, int write) {
    const char *bad = getenv("EXT2HOST_BAD_LBA");       /* a sector that cannot be read (tests of the error paths) */

    if (lba + nsec > g_sectors) return -1;
    if (!write) g_reads++;
    if (!write && bad && *bad) {
        unsigned long b = strtoul(bad, NULL, 10);
        if (b >= lba && b < lba + nsec) return -1;
    }
    ssize_t r = write ? pwrite(g_img, buf, nsec * 512, (off_t)lba * 512) : pread(g_img, buf, nsec * 512, (off_t)lba * 512);
    if (write) { g_writes++; if (g_log) log_put(lba, nsec, 0, buf); }
    return r == (ssize_t)(nsec * 512) ? 0 : -1;
}

int host_disk_flush(void) {
    g_flushes++;
    if (g_log) log_put(0, 0, 1, NULL);
    return fsync(g_img);
}


void spinlock_init(void *l) { (void)l; }
void spinlock_acquire(void *l) { (void)l; }
void spinlock_release(void *l) { (void)l; }
bool spinlock_try_acquire(void *l) { (void)l; return true; }
bool spinlock_try_acquire_irqsave(void *l, unsigned long *f) { (void)l; *f = 0; return true; }
unsigned long spinlock_acquire_irqsave(void *l) { (void)l; return 0; }
void spinlock_release_irqrestore(void *l, unsigned long f) { (void)l; (void)f; }
void mutex_lock(void *m) { (void)m; }
bool mutex_trylock(void *m) { (void)m; return true; }
void mutex_unlock(void *m) { (void)m; }
size_t _raw_copy_to_user(void *u, const void *k, size_t n) { memcpy(u, k, n); return 0; }

static void no_block(const char *what) { fprintf(stderr, "harness: unexpected blocking in %s\n", what); abort(); }
void drv_wait_uninterruptible(void *q) { (void)q; no_block("wait"); }
int drv_wait_locked(void *q, void *l) { (void)q; (void)l; no_block("wait_locked"); return 0; }
void drv_wake_all(void *q) { (void)q; }
void drv_wake_queue(void *q) { (void)q; }
void yield(void) { no_block("yield"); }

/* A guest without memory: with host_fail_every = N about one allocation in N fails, the same ones on every run. */
unsigned host_fail_every;
unsigned long host_failed;
void *kmalloc(size_t n) {
    static unsigned long long s = 88172645463325252ull;

    if (host_fail_every) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        if (s % host_fail_every == 0) { host_failed++; return NULL; }
    }
    return malloc(n);
}
void *kmalloc_spare(size_t n) { return kmalloc(n); }
void kfree(void *p) { free(p); }
unsigned long timer_uptime_ms(void) { return 0; }      /* reclaim waits for other CPUs with these two: there are none */
void ipi_poll(void) { }

/* The harness has the low memory of a small guest, 256 MiB, and what the two caches hold is not free: they are made to
 * give memory back, and to write at 32 MiB of dirty pages, as in the guests the driver really runs in. With 4 GiB a fuzz case that reads a
 * sparse file of a few GiB kept 2 GiB of zero pages and, under ASAN, grew to 3.4 GiB, which the kernel's
 * out-of-memory killer ended on a loaded 8 GiB host (ext2/fuzz_host then failed without a message). */
size_t buddy_total_pages(unsigned z) { (void)z; return 1u << 16; }
size_t buddy_free_pages_count(unsigned z) {
    extern struct { uint64_t hits, misses, evicted, count, dirty; } g_cs_page, g_cs_buffer;     /* cachestat.h */
    uint64_t held = g_cs_page.count + g_cs_buffer.count;

    (void)z;
    return held < 1u << 16 ? (1u << 16) - (size_t)held : 0;
}

/* The kernel command line of the harness: only the length of the unused-name list (coal.dcache), 1024 unless the
 * environment's EXT2HOST_DCACHE says otherwise (a short list makes inodes leave memory while their pages stay). */
bool cmdline_get(const char *key, unsigned nth, char *out, size_t cap) {
    const char *v = getenv("EXT2HOST_DCACHE");

    if (nth || strcmp(key, "coal.dcache")) return false;
    snprintf(out, cap, "%s", v && *v ? v : "1024");
    return true;
}

bool cmdline_number(const char *s, const char **end, uint64_t *out) {
    char *e;

    *out = strtoull(s, &e, 0);
    if (end) *end = e;
    return e != s;
}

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
