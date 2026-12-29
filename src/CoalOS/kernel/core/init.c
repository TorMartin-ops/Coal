/**
 * @file init.c
 * @brief Boot sequence: runs once from main() after the Multiboot2 stub.
 */
#define LOG_MODULE "boot"
#include <kernel/core/init.h>
#include <kernel/core/log.h>
#include <kernel/core/boot_info.h>
#include <kernel/core/acpi.h>
#include <kernel/core/cmdline.h>
#include <kernel/cpu/smp.h>
#include <kernel/cpu/syscall_fast.h>
#include <kernel/process/stalldump.h>
#include <kernel/lib/random.h>
#include <kernel/drivers/virtio/virtio.h>
#include <kernel/cpu/percpu.h>
#include <kernel/cpu/idt.h>
#include <kernel/cpu/syscall.h>
#include <kernel/process/vdso.h>
#include <kernel/drivers/timer/clock.h>
#include <kernel/process/fpu.h>
#include <kernel/memory/paging.h>
#include <kernel/memory/frame.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/drivers/display/serial.h>
#include <kernel/drivers/display/terminal.h>
#include <kernel/drivers/display/console_dev.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/drivers/timer/timer.h>
#include <kernel/drivers/input/keyboard.h>
#include <kernel/drivers/input/keyboard_hw.h>
#include <kernel/drivers/input/keymap.h>
#include <kernel/process/scheduler.h>
#include <kernel/process/process.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/net/net.h>
#include <kernel/fs/vfs/fs_init.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/lib/port_io.h>
#include <kernel/lib/string.h>
#include <kernel/lib/assert.h>
#include <kernel/debug/ksan.h>
#include <kernel/debug/racecheck.h>
#include <kernel/memory/kfence.h>

#define INIT_PATH "/sbin/init"

/* Waits up to `us` microseconds of TSC time for (status & mask) == want on the keyboard controller. The delays used to be
 * loop counts, whose length depends on the CPU (a PAUSE takes 10 to 140 cycles) and on the hypervisor. */
static bool kbc_wait(uint8_t mask, uint8_t want, uint32_t us) {
    uint64_t span = (uint64_t)clock_tsc_khz() * us / 1000, t0 = tsc_read();

    for (uint32_t n = 0;; n++) {
        if ((inb(KBC_STATUS_PORT) & mask) == want) return true;
        if (span ? tsc_read() - t0 >= span : n >= KBC_WAIT_TIMEOUT_CYCLES) return false;
        asm volatile("pause");
    }
}

/* Keyboard controller: interrupts on and scancode translation on (config 0x41);
 * every other bit stays as the controller reports it. Every wait polls the status register and ends as soon as the
 * controller is ready (QEMU: at once; hardware: microseconds), instead of spinning a fixed count. */
static void configure_keyboard_controller(void) {
    uint8_t config = 0;

    if (inb(KBC_STATUS_PORT) == KBC_ABSENT_STATUS) return;
    outb(KBC_CMD_PORT, KBC_CMD_READ_CONFIG);
    if (kbc_wait(KBC_SR_OBF, KBC_SR_OBF, 10000)) config = inb(KBC_DATA_PORT);
    config = (config | KBC_CFG_INT_KB | KBC_CFG_TRANSLATION) & ~KBC_CFG_DISABLE_KB;

    kbc_wait(KBC_SR_IBF, 0, 10000);
    outb(KBC_CMD_PORT, KBC_CMD_WRITE_CONFIG);
    kbc_wait(KBC_SR_IBF, 0, 10000);
    outb(KBC_DATA_PORT, config);

    kbc_wait(KBC_SR_IBF, 0, 10000);                                  /* let it apply */
    for (int n = 0; n < KBC_FLUSH_MAX_ATTEMPTS && kbc_wait(KBC_SR_OBF, KBC_SR_OBF, 200); n++)
        (void)inb(KBC_DATA_PORT);                                    /* drop stale bytes */
}

/* coal.seed=N makes /dev/urandom, getrandom and AT_RANDOM repeatable, for tests. */
static void seed_random_from_cmdline(void) {
    char word[24];
    uint64_t seed;

    if (cmdline_get("coal.seed", 0, word, sizeof(word)) && cmdline_number(word, NULL, &seed)) random_seed(seed);
}

void kernel_main_init(uint32_t magic, uintptr_t boot_info) {
    struct boot_memmap map;

    ksan_early_init();
    serial_init(SERIAL_COM1);
    serial_init(SERIAL_COM2);
    terminal_init();
    console_dev_init();
    kprintf("Coal OS %s", COAL_VERSION);

    cpu_init_boot();
    cmdline_init(boot_info_cmdline(magic, boot_info));
    seed_random_from_cmdline();
    acpi_init(magic, boot_info);                    /* reads the tables through the boot map, before memory_init */
    boot_info_memmap(magic, boot_info, &map);
    memory_init(&map);
    ksan_init();
    racecheck_init();
#ifdef COAL_DEBUG_KERNEL
    kfence_init();
#endif
    idt_init();
    timer_early_init();
    clock_init();
    vdso_init();
    timer_init();
    stall_watchdog_init();
    LOG_INFO("timer: %s, tsc %u kHz (%s)", timer_device_name(), clock_tsc_khz(), timer_tsc_source());
    /* A test run or a recording says how it was started, so that a replay bundle cannot claim other options unnoticed. */
    if (cmdline_has("coal.test") || cmdline_has("coal.rr")) LOG_INFO("options: %s", cmdline_raw());
    fpu_init();
    scheduler_init();
    keyboard_init();
    {                                               /* coal.keymap=us|no (default Norwegian) */
        char km[8];
        keymap_load(cmdline_get("coal.keymap", 0, km, sizeof(km)) && strcmp(km, "us") == 0 ? KEYMAP_US_QWERTY : KEYMAP_NORWEGIAN);
    }
    net_init();
    virtio_init();

    if (fs_init() != FS_SUCCESS) KERNEL_PANIC_HALT("cannot mount the root file system");
    pcb_t *init = create_user_process(INIT_PATH);
    if (!init) KERNEL_PANIC_HALT("cannot start " INIT_PATH);
    if (cmdline_key()[0]) vfs_deny_write(INIT_PATH);        /* its pages are the file's: a test could rewrite the code that reports it */
    scheduler_add_task(init);
    fs_start_flusher();

    smp_init();
    syscall_fast_init();
    configure_keyboard_controller();
    LOG_INFO("starting %s", INIT_PATH);
    klog_console_quiet();
    racecheck_start();
    asm volatile("sti");
    scheduler_start();
    KERNEL_PANIC_HALT("scheduler_start() returned");
}
