/**
 * @file acpi.h
 * @brief The ACPI tables a PC kernel needs without an AML interpreter: the CPUs of the MADT, the power-management
 *        and reset registers of the FADT and the S5 sleep type of the DSDT.
 *
 * acpi_init() runs early (before the heap) and only reads; results live in static storage. Every caller has a
 * fallback for a machine without ACPI (QEMU's -machine microvm,acpi=off, old firmware).
 */
#ifndef KERNEL_CORE_ACPI_H
#define KERNEL_CORE_ACPI_H

#include <kernel/core/types.h>

#define ACPI_MAX_CPUS 64

/** Finds the RSDP (from the loader, else in the BIOS areas) and parses the MADT and FADT. */
void acpi_init(uint32_t magic, uintptr_t boot_info);

/** Number of enabled processors in the MADT (0: no MADT) and the local APIC id of the i-th one. */
unsigned acpi_cpu_count(void);
uint32_t acpi_cpu_apic_id(unsigned i);

/** Powers the machine off through ACPI S5, then through the fixed ports of QEMU, Bochs and VirtualBox. Never returns. */
void acpi_power_off(void) __attribute__((noreturn));

/** Resets the machine: FADT reset register, port 0xCF9, the keyboard controller, then a triple fault. Never returns. */
void acpi_reboot(void) __attribute__((noreturn));

#endif
