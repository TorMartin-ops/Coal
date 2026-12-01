/**
 * @file smp.h
 * @brief Application processor bring-up (coal.smp=N).
 */
#ifndef KERNEL_CPU_SMP_H
#define KERNEL_CPU_SMP_H

#include <kernel/core/types.h>

#define AP_TRAMPOLINE_PHYS 0x8000u     /* real-mode start code; with the page above it never goes to the allocator */
#define AP_RESERVED_END    0xA000u

/** Starts the CPUs asked for by coal.smp=N. Call with interrupts off, after the timer and local APIC are set up. */
void smp_init(void);

/** Set by the boot CPU when every started CPU may join the scheduler. */
extern volatile uint32_t g_smp_go;

#endif
