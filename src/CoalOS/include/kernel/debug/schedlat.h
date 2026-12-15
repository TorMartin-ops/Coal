/**
 * @file schedlat.h
 * @brief Debug kernel: the longest stretch a CPU ran with interrupts off, with a backtrace (/proc/schedlat).
 *
 * The kernel can switch tasks wherever interrupts are on (a clock event calls schedule()), so a stretch that cannot be preempted
 * is one with interrupts off. local_irq_save() that turns them off starts a stretch, local_irq_restore() that turns them on again
 * ends it; any interrupt delivery proves they were on and cancels a stretch whose end was a raw sti. The longest stretch is kept
 * with the backtrace where it ended and the address where it began.
 */
#ifndef KERNEL_DEBUG_SCHEDLAT_H
#define KERNEL_DEBUG_SCHEDLAT_H

#include <kernel/core/types.h>

#ifdef COAL_DEBUG_KERNEL
extern volatile int g_schedlat_on;              /* set once per-CPU data and the clock work */
void schedlat_irqs_off(uintptr_t ip);
void schedlat_irqs_on(void);
void schedlat_irq_entry(void);
size_t schedlat_format(char *out, size_t cap);
#else
static inline size_t schedlat_format(char *out, size_t cap) { (void)out; (void)cap; return 0; }
#endif

#endif
