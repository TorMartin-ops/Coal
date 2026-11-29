#ifndef KERNEL_STALLDUMP_H
#define KERNEL_STALLDUMP_H

struct isr_frame;

/** Prints every thread's state, wait channel, held locks and backtrace. `frame` is the interrupted context (NMI) or NULL. */
void stall_dump(const char *why, const struct isr_frame *frame);
/** Starts the watchdog when `coal.stall=SECONDS` is on the command line (the debug kernel: 60 by default). */
void stall_watchdog_init(void);

#ifdef COAL_DEBUG_KERNEL
/** Self-test: two calls with 0 and 1 from two threads deadlock on two mutexes; release lets them finish. */
void stall_selftest_deadlock(int which);
void stall_selftest_release(void);
#endif

#endif
