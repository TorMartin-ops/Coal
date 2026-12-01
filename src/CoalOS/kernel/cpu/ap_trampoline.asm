; Start-up code of the application processors. A SIPI makes a CPU run real-mode code at physical vector << 12: this block is
; copied to 0x8000 (vector 0x08) by smp_init. It goes real mode -> protected mode -> long mode on the boot page tables (which
; map the first 4 GiB 1:1, the direct map and the kernel image), then calls ap_main(index) on the stack the boot CPU left in the
; data words at the end. Every reference inside the block is written as T(label): the address once the block sits at 0x8000.

%define BASE 0x8000
%define T(x) (BASE + ((x) - ap_tramp_start))

extern ap_main

section .rodata
global ap_tramp_start, ap_tramp_end, ap_tramp_cr3, ap_tramp_stack, ap_tramp_index

bits 16
ap_tramp_start:
    cli
    cld
    mov     ax, cs
    mov     ds, ax
    o32 lgdt [gdtr - ap_tramp_start]
    mov     eax, cr0
    or      eax, 1
    mov     cr0, eax
    jmp     dword 0x08:T(p32)

bits 32
p32:
    mov     ax, 0x10
    mov     ds, ax
    mov     es, ax
    mov     ss, ax
    mov     fs, ax
    mov     gs, ax
    mov     eax, cr4
    or      eax, 0x20                   ; PAE
    mov     cr4, eax
    mov     eax, [T(ap_tramp_cr3)]
    mov     cr3, eax
    mov     ecx, 0xC0000080             ; EFER
    rdmsr
    or      eax, 0x900                  ; LME | NXE
    wrmsr
    mov     eax, cr0
    or      eax, 0x80000000             ; PG
    mov     cr0, eax
    jmp     dword 0x18:T(p64)

bits 64
p64:
    mov     rsp, [abs T(ap_tramp_stack)]
    mov     edi, [abs T(ap_tramp_index)]
    mov     rax, ap_main                ; the kernel image is mapped high on these tables
    call    rax
hang:
    cli
    hlt
    jmp     hang

align 8
gdt:
    dq 0
    dq 0x00CF9A000000FFFF               ; 0x08 32-bit code
    dq 0x00CF92000000FFFF               ; 0x10 data
    dq 0x00AF9A000000FFFF               ; 0x18 64-bit code
gdtr:
    dw 4 * 8 - 1
    dd T(gdt)
align 8
ap_tramp_stack: dq 0
ap_tramp_cr3:   dd 0
ap_tramp_index: dd 0
ap_tramp_end:

section .note.GNU-stack noalloc noexec nowrite progbits
