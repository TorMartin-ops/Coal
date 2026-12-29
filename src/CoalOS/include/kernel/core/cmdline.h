/**
 * @file cmdline.h
 * @brief Kernel command line from the boot loader ("root=/dev/vda virtio_mmio.device=512@0xfeb00000:5").
 *
 * The line is a list of whitespace-separated words; "key=value" words carry a value,
 * bare words are flags. A key may repeat.
 */
#ifndef KERNEL_CORE_CMDLINE_H
#define KERNEL_CORE_CMDLINE_H

#include <kernel/core/types.h>

/** Copies the command line (NULL for none) out of the loader's information, cut to 255 bytes. Call once, early. */
void cmdline_init(const char *line);

/**
 * The value of a first word "coal.key=..." ("" for none, at most CMDLINE_KEY_MAX - 1 bytes). It shows that a result line comes
 * from init and not from the program under test, so it is taken out of the line: /proc/cmdline and the log do not have it.
 */
#define CMDLINE_KEY_MAX 33
const char *cmdline_key(void);

/** The whole line (empty when the loader gave none), without the key. */
const char *cmdline_raw(void);

/**
 * Value of the nth (from 0) "key=value" word, copied into out (NUL terminated, cut to cap).
 * Returns false when there is no such word.
 */
bool cmdline_get(const char *key, unsigned nth, char *out, size_t cap);

/** True when the bare word `key` or any "key=..." word is present. */
bool cmdline_has(const char *key);

/** Parses an unsigned number in decimal or 0x hexadecimal; returns false on junk or overflow. */
bool cmdline_number(const char *s, const char **end, uint64_t *out);

#endif
