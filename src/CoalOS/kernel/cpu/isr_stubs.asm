; CPU exception (0-31) and hardware IRQ (32-47, local APIC) entry stubs.
;
; Every stub builds the frame described by isr_frame_t: a dummy error code where the CPU pushes none, the
; vector, then the 15 general registers. An entry from user mode executes swapgs first, so %gs is the
; kernel's per-CPU base from there on. NMI, #DF and #MC can arrive between a swapgs and the instruction
; that needed it (and on their own IST stack), so they decide from the GS base itself, not from CS.

bits 64
default rel

%include "kernel/cpu/cpu_defs.inc"

extern isr_common_handler       ; void isr_common_handler(isr_frame_t *)
extern isr_paranoid_handler
extern g_cpu_smap
extern g_percpu_lo
extern g_percpu_hi

section .text

; SMAP: user code can run with RFLAGS.AC set, which would open every user page to the kernel until the saved
; flags are restored. Clear it on every entry.
%macro CLAC_IF_SMAP 0
    cmp     byte [g_cpu_smap], 0
    je      %%no
    clac
%%no:
%endmacro

%macro ISR_NOERR 1
isr%1:
    push    qword 0
    push    qword %1
    jmp     isr_common
%endmacro

%macro ISR_ERR 1
isr%1:
    push    qword %1
    jmp     isr_common
%endmacro

%macro ISR_PARANOID 1
isr%1:
    %if %1 = 8
    push    qword %1
    %else
    push    qword 0
    push    qword %1
    %endif
    jmp     isr_paranoid
%endmacro

%macro IRQ 1
irq%1:
    push    qword 0
    push    qword IRQ_BASE + %1
    jmp     isr_common
%endmacro

%assign v 0
%rep 32
    %if v = 2 || v = 8 || v = 18
        ISR_PARANOID v
    %elif v = 10 || v = 11 || v = 12 || v = 13 || v = 14 || v = 17 || v = 21 || v = 29 || v = 30
        ISR_ERR v
    %else
        ISR_NOERR v
    %endif
%assign v v+1
%endrep

%assign i 0
%rep 16
    IRQ i
%assign i i+1
%endrep
IRQ 16                          ; local APIC timer (vector 0x30)
IRQ 31                          ; local APIC spurious interrupt (vector 0x3F)
IRQ 208                         ; IPIs: reschedule (0xF0), TLB shootdown (0xF1), stop (0xF2), call (0xF3)
IRQ 209
IRQ 210
IRQ 211

isr_common:
    cld
    PUSH_GPRS
    CLAC_IF_SMAP
    cmp     qword [rsp + F_INT_NO], 10          ; #TS, #NP, #SS, #GP
    jb      .not_iret
    cmp     qword [rsp + F_INT_NO], 13
    ja      .not_iret
    lea     rax, [rel interrupt_iret]
    cmp     [rsp + F_RIP], rax
    je      .bad_iret
.not_iret:
    test    byte [rsp + F_CS], 3
    jz      .in_kernel
    swapgs
.in_kernel:
    mov     rdi, rsp
    call    isr_common_handler
    jmp     interrupt_return

; The iretq of interrupt_return faulted: the frame it returns through holds a value the CPU refuses (a signal frame
; or a clone() with a bad rip or rsp that reached it). interrupt_return had already loaded the user's GS, which
; no C code may run on. Make the exception look as if user code had raised it: the user's own frame replaces the
; kernel-mode one, kernel GS goes back in, and the fault is a fatal or handled signal like any other from ring 3.
.bad_iret:
    mov     rax, [rsp + F_RSP]                  ; the frame iretq was reading
    test    byte [rax + 8], 3
    jz      .not_iret                           ; a return to the kernel never gets here with a bad frame: let it panic
    swapgs
    mov     rcx, [rax]
    mov     [rsp + F_RIP], rcx
    mov     rcx, [rax + 8]
    mov     [rsp + F_CS], rcx
    mov     rcx, [rax + 16]
    mov     [rsp + F_RFLAGS], rcx
    mov     rcx, [rax + 24]
    mov     [rsp + F_RSP], rcx
    mov     rcx, [rax + 32]
    mov     [rsp + F_SS], rcx
    jmp     .in_kernel

; Leaves the kernel with iretq. Every path that returns through a frame ends here: interrupts and
; exceptions, system calls that cannot use sysret, and the first run of a new task (ret_from_fork).
global interrupt_return
interrupt_return:
    cli
    test    byte [rsp + F_CS], 3
    jz      .to_kernel
    BKL_RELEASE                 ; every return to user mode leaves the kernel lock
    swapgs
.to_kernel:
    POP_GPRS
    add     rsp, 16             ; int_no, err_code
global interrupt_iret
interrupt_iret:
    iretq

isr_paranoid:
    cld
    PUSH_GPRS
    CLAC_IF_SMAP
    xor     ebx, ebx            ; rbx: nonzero if swapgs has to be undone
    mov     ecx, MSR_GS_BASE
    rdmsr
    shl     rdx, 32
    or      rax, rdx
    cmp     rax, [g_percpu_lo]  ; user code can load any canonical address into GS (wrgsbase): only a per-CPU
    jb      .gs_is_user         ; structure counts as the kernel's base
    cmp     rax, [g_percpu_hi]
    jb      .gs_is_kernel
.gs_is_user:
    swapgs
    mov     ebx, 1
.gs_is_kernel:
    mov     rdi, rsp
    call    isr_paranoid_handler
    test    ebx, ebx
    jz      .done
    swapgs
.done:
    POP_GPRS
    add     rsp, 16
    iretq

; New tasks "return" here with an isr_frame_t above the alignment slot scheduler_make_context leaves, so the
; first run of a process is an ordinary return to user mode.
global ret_from_fork
ret_from_fork:
    add     rsp, 8
    jmp     interrupt_return

; Entry points indexed by vector 0..63; 0 marks vectors without a stub.
section .rodata
global isr_stub_table
isr_stub_table:
%assign v 0
%rep 256
    %if v >= 48 && v != 48 && v != 63 && (v < 240 || v > 243)
        dq 0
    %elif v < 32
        dq isr %+ v
    %else
        %assign n v - 32
        dq irq %+ n
    %endif
%assign v v+1
%endrep

section .note.GNU-stack noalloc noexec nowrite progbits
