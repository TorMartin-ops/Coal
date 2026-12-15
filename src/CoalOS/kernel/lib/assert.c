#include <kernel/core/types.h>
#include <kernel/lib/assert.h>
#include <kernel/core/log.h>
#include <kernel/cpu/ipi.h>
#ifdef COAL_DEBUG_KERNEL
#include <kernel/debug/ksan.h>
#endif

void kernel_panic(const char *msg, const char *file, int line) {
    asm volatile("cli");
    kprintf("KERNEL PANIC: %s at %s:%d", msg, file, line);
#ifdef COAL_DEBUG_KERNEL
    ksan_backtrace();
#else
    {   /* no frame pointers in this build: the code addresses found on the stack, innermost first (resolve with nm) */
        extern char _kernel_text_start[], _kernel_text_end[];
        const uintptr_t *sp = (const uintptr_t *)__builtin_frame_address(0);

        kprintf("  stack code addresses:");
        for (int i = 0, n = 0; i < 400 && n < 24; i++)
            if (sp[i] >= (uintptr_t)_kernel_text_start && sp[i] < (uintptr_t)_kernel_text_end) {
                kprintf("   %#lx", (unsigned long)sp[i]);
                n++;
            }
    }
#endif
    ipi_dead_loop();                            /* other CPUs must not wait for this one's TLB acks */
}
