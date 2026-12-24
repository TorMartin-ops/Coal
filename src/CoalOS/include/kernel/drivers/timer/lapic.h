/**
 * @file lapic.h
 * @brief Local APIC timer as clock event device (TSC-deadline mode if the CPU has it, one-shot otherwise).
 */
#ifndef KERNEL_DRIVERS_TIMER_LAPIC_H
#define KERNEL_DRIVERS_TIMER_LAPIC_H

#include <kernel/drivers/timer/timer.h>

#define LAPIC_TIMER_VECTOR 0x30
#define LAPIC_SPURIOUS_VECTOR 0x3F

/** Enables the local APIC and calibrates its timer against the TSC.
 *  Returns NULL if there is no local APIC or no TSC; the caller then falls back to the PIT. */
const struct clockevent *lapic_clockevent_init(void);

/** True once the boot CPU's local APIC is mapped and enabled. */
bool lapic_ready(void);

/** The local APIC id of the CPU running this. */
uint32_t lapic_id(void);

/** Enables the local APIC of an application processor: TPR 0, spurious vector, NMI on LINT1, LINT0 masked (the boot CPU takes the PIC). */
void lapic_ap_init(void);

/** INIT, SIPI, SIPI to the CPU with this APIC id; it starts at physical vector << 12. */
/** Acknowledges the interrupt being served. */
void lapic_eoi(void);

/** Task priority: vectors whose class (vector >> 4) is not above tpr >> 4 are held back. */
void lapic_set_tpr(uint32_t tpr);

/** The boot CPU's LINT0, the way in for the PIC's interrupts, which the task priority does not hold back: masked or passed through.
 *  An interrupt the PIC raises meanwhile stays raised and arrives when LINT0 is opened. Hold it before lapic_set_tpr(): QEMU (TCG) looks
 *  again at what it has already signalled to the CPU only when the priority is written, and else takes "interrupt -1", a #GP. */
void lapic_pic_hold(bool hold);

/** Sends a fixed IPI with this vector to the CPU with the given APIC id. */
void lapic_send_ipi(uint32_t apic_id, uint8_t vector);
/** Sends an NMI to the CPU with this LAPIC id (debug self tests). */
void lapic_send_nmi(uint32_t apic_id);

/** Turns the local APIC timer of this CPU on in the mode the boot CPU chose (the clock event device is shared). */
void lapic_timer_local_init(void);

void lapic_start_ap(uint32_t apic_id, uint8_t vector);

#endif
