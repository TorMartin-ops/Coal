/**
 * @file ahci.h
 * @brief AHCI (SATA) disks: "sda", "sdb", ... in the order of the controllers on the PCI bus and their ports.
 *
 * The disk of QEMU's q35 machine, of VirtualBox's default SATA controller and of VMware's SATA controller. One
 * command at a time per port, polled (no interrupts), DMA straight into direct-mapped buffers.
 */
#ifndef KERNEL_DRIVERS_STORAGE_AHCI_H
#define KERNEL_DRIVERS_STORAGE_AHCI_H

#include <kernel/drivers/storage/block_device.h>

/** Fills dev for the named SATA disk; probes the controllers the first time. */
int ahci_attach(const char *name, block_device_t *dev);

#endif
