/**
 * @file vmgen.h
 * @brief VM generation: how many times this machine was restored from a snapshot or forked, and the hook that
 *        tells the kernel about it (the host writes /dev/vmgen through agentd).
 */
#ifndef KERNEL_CORE_VMGEN_H
#define KERNEL_CORE_VMGEN_H

#include <kernel/core/types.h>

/** The current generation: 0 for a machine that was booted, +1 for each restore or fork it went through. */
uint64_t vmgen_generation(void);

/** The machine was restored or forked: sets the generation and CLOCK_REALTIME (unix seconds and ns). */
void vmgen_restored(uint64_t generation, uint64_t unix_s, uint32_t unix_ns);

/** "/dev/vmgen" and "/proc/vmgen" text: "generation N\nrestores M\n". */
size_t vmgen_format(char *out, size_t size);

/** Parses "<generation> <unix seconds> <ns>" (what the host writes) and applies it. Returns false if malformed. */
bool vmgen_apply_text(const char *text, size_t len);

#endif
