/* The last bytes written to the serial port before a power-off reach the host. This is how init ends every test run: it
 * writes the result line to /dev/ttyS0 and powers off at once. write() returns when the bytes are queued in the UART
 * driver's ring; the ring is emptied 16 bytes per UART interrupt, which only the boot CPU takes. When that interrupt
 * has not been taken by the time another CPU powers off (the boot CPU busy or, in QEMU under host load, its vCPU thread
 * not running), the result line arrived cut short and the kit reported CRASH (threads/tlb_cow_musl, train-fix-2).
 *
 * The program does what init does with a larger tail, and makes the late interrupt certain: a test hook
 * (COAL_REBOOT_CMD_SERIAL_HOLD) keeps the serial interrupts masked at the PIC, so each write sends only what fits into
 * the UART's empty FIFO and leaves the rest queued. It writes PAYLOAD_LINES numbered lines, its check summary and a
 * result line in init's format, and powers off at once. The kit checks that every payload line arrived whole and in
 * order (check_serial_tail in threads_suites.py); a cut tail also loses the result line (verdict CRASH). Init runs the
 * tests as root, which the hook and reboot(2) need. */
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define PAYLOAD_LINES 100                       /* 7 KB: more than the driver's 2 KiB ring holds */
#define LINE_LEN      72                        /* "serial_tail: line NN " + filler + "\n" */
#define REBOOT_MAGIC1 0xfee1dead
#define REBOOT_MAGIC2 672274793
#define REBOOT_POWER_OFF   0x4321fedc
#define REBOOT_SERIAL_HOLD 0x57A11D11u          /* COAL_REBOOT_CMD_SERIAL_HOLD (include/kernel/cpu/linux_abi.h) */

static long now_ns(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

int main(void) {
    long start = now_ns();
    char line[LINE_LEN + 1];

    CHECK(syscall(SYS_reboot, REBOOT_MAGIC1, REBOOT_MAGIC2, REBOOT_SERIAL_HOLD, 1) == 0);
    for (int i = 0; i < PAYLOAD_LINES; i++) {
        int n = snprintf(line, sizeof line, "serial_tail: line %02d ", i);

        memset(line + n, 'a' + i % 26, LINE_LEN - 1 - n);
        line[LINE_LEN - 1] = '\n';
        line[LINE_LEN] = '\0';
        fputs(line, stdout);
    }
    printf("serial_tail: %d checks, %d failed\n", g_checks, g_failed);
    /* init's result line, then init's power-off, with the serial interrupts still held back */
    printf("\n@@COALTEST exit=%d signal=0 timeout=0 ns=%ld\n", g_failed != 0, now_ns() - start);
    fflush(stdout);
    syscall(SYS_reboot, REBOOT_MAGIC1, REBOOT_MAGIC2, REBOOT_POWER_OFF, 0);
    printf("serial_tail: reboot returned\n");
    return 1;
}
