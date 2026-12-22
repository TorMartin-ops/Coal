/**
 * @file fs_init.c
 * @brief File system bring-up: root disk, /dev and /proc.
 */
#define LOG_MODULE "fs"
#include <kernel/core/log.h>
#include <kernel/core/cmdline.h>
#include <kernel/process/process.h>
#include <kernel/process/scheduler.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/lib/string.h>
#include <kernel/fs/vfs/fs_init.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/memory/mapcache.h>
#include <kernel/fs/fat/fat.h>
#include <kernel/fs/ext2.h>
#include <kernel/fs/devfs.h>
#include <kernel/fs/procfs.h>
#include <kernel/fs/tmpfs.h>
#include <kernel/drivers/storage/disk.h>
#include <kernel/drivers/storage/buffer_cache.h>
#include <kernel/drivers/wait.h>

#define MAX_DISKS    6
#define NAME_LEN     8

/* Attached disks; a disk keeps the pointer to its name, so the names live here. */
static struct { disk_t disk; char name[NAME_LEN]; } g_disks[MAX_DISKS];

static bool attach(const char *name) {
    int free_slot = -1;

    if (strlen(name) >= NAME_LEN) return false;
    for (int i = 0; i < MAX_DISKS; i++) {
        if (g_disks[i].disk.initialized && strcmp(g_disks[i].name, name) == 0) return true;
        if (!g_disks[i].disk.initialized && free_slot < 0) free_slot = i;
    }
    if (free_slot < 0) return false;
    strcpy(g_disks[free_slot].name, name);
    return disk_init(&g_disks[free_slot].disk, g_disks[free_slot].name) == 0 &&
           buffer_register_disk(&g_disks[free_slot].disk) == 0;
}

int fs_attach_disk(const char *name) {
    return attach(name) ? 0 : -ENODEV;
}

disk_t *fs_disk(const char *name) {
    for (int i = 0; i < MAX_DISKS; i++)
        if (g_disks[i].disk.initialized && strcmp(g_disks[i].name, name) == 0) return &g_disks[i].disk;
    return NULL;
}

/* Writes cached changes to the disk every few seconds, so a crash loses only a short window. coal.flush=MS changes the
 * interval, coal.flush=0 turns the thread off (tests that want the disk writes to depend on the program alone). */
#define FLUSH_INTERVAL_MS 5000

static uint32_t g_flush_ms = FLUSH_INTERVAL_MS;
static drv_waitq_t g_flush_wait;
static bool g_flush_now;

void fs_flush_soon(void) {
    uintptr_t fl;

    if (g_flush_now) return;
    fl = local_irq_save();
    g_flush_now = true;
    drv_wake_queue(&g_flush_wait);
    local_irq_restore(fl);
}

static void flusher(void) {
    for (;;) {
        uintptr_t fl = local_irq_save();

        if (!g_flush_now) drv_wait_timeout(&g_flush_wait, g_flush_ms);
        local_irq_restore(fl);
        g_flush_now = false;                                /* asked for from here on: another round */
        vfs_sync();
        mc_close_idle();
    }
}

void fs_start_flusher(void) {
    char v[12];

    if (cmdline_get("coal.flush", 0, v, sizeof v)) {
        g_flush_ms = 0;
        for (const char *c = v; *c >= '0' && *c <= '9'; c++) g_flush_ms = g_flush_ms * 10 + (uint32_t)(*c - '0');
        if (!g_flush_ms) return;
    }
    if (!process_spawn_kernel("flush", flusher)) LOG_WARN("no flusher thread");
}

int fs_init(void) {
    vfs_init();
    int rc = fat_register_driver();
    if (rc == 0) rc = ext2_init();
    if (rc == 0) rc = devfs_init();
    if (rc == 0) rc = procfs_init();
    if (rc == 0) rc = tmpfs_init();
    if (rc == 0) rc = ctxfs_init();
    if (rc < 0) { LOG_ERROR("driver registration failed: %d", rc); return rc; }

    char root[32];                                          /* root=/dev/vda or root=vda; else the virtio disk, else the first ATA disk */
    if (!cmdline_get("root", 0, root, sizeof(root))) strcpy(root, attach("vda") ? "vda" : "hda");
    else if (strncmp(root, "/dev/", 5) == 0) memmove(root, root + 5, strlen(root) - 4);
    if (strncmp(root, "PARTUUID=", 9) == 0) {               /* PARTUUID=<MBR signature, 8 hex digits>-<partition, 2 digits> */
        uint32_t id = 0;
        unsigned part = 0, i = 9;
        for (; i < 17 && root[i]; i++) {
            char c = root[i];
            unsigned v = c >= '0' && c <= '9' ? (unsigned)(c - '0') : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10)
                       : c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10) : 16u;
            if (v > 15) break;
            id = id << 4 | v;
        }
        if (i == 17 && root[17] == '-') for (i = 18; root[i] >= '0' && root[i] <= '9'; i++) part = part * 10 + (unsigned)(root[i] - '0');
        char name[5];
        if (!disk_find_partuuid(id, part, name)) { LOG_ERROR("no disk with %s", root); return -ENODEV; }
        LOG_INFO("%s is %s", root, name);
        strcpy(root, name);
    }
    if (strlen(root) >= NAME_LEN || !attach(root)) rc = -ENODEV;
    if (rc == 0) {
        char type[8];                                       /* rootfstype=ext2|fat, else whatever the disk holds */

        if (!cmdline_get("rootfstype", 0, type, sizeof(type))) strcpy(type, ext2_probe(fs_disk(root)) ? "ext2" : "fat");
        if (strcmp(type, "vfat") == 0) strcpy(type, "fat");
        rc = vfs_mount("/", type, root, cmdline_has("ro") ? "ro" : NULL);
    }
    if (rc < 0) { LOG_ERROR("cannot mount root from %s: %d", root, rc); return rc; }

    if (vfs_mount("/dev", "devfs", NULL, NULL) < 0) LOG_WARN("/dev not mounted");
    if (vfs_mount("/proc", "procfs", NULL, NULL) < 0) LOG_WARN("/proc not mounted");
    vfs_mkdir_at(&vfs_root, "run", 0755);                   /* the root disk may predate /run */
    vfs_mkdir_at(&vfs_root, "tmp", 01777);
    if (vfs_mount("/tmp", "tmpfs", NULL, "mode=1777") < 0) LOG_WARN("/tmp stays on the root disk");
    if (vfs_mount("/run", "tmpfs", NULL, "mode=0755") < 0) LOG_WARN("/run not mounted");
    if (vfs_mount("/dev/shm", "tmpfs", NULL, "mode=1777") < 0) LOG_WARN("/dev/shm not mounted");
    vfs_mount_log_quiet();
    return 0;
}

