#ifndef KERNEL_STALLDUMP_H
#define KERNEL_STALLDUMP_H

struct isr_frame;

/** Prints every thread's state, wait channel, held locks and backtrace. `frame` is the interrupted context (NMI) or NULL. */
void stall_dump(const char *why, const struct isr_frame *frame);
/** Starts the watchdog when `coal.stall=SECONDS` is on the command line (the debug kernel: 60 by default). */
void stall_watchdog_init(void);

#endif
