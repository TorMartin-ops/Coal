; Kernel context switch.
;
; simple_switch saves the callee-saved registers and the flags on the old kernel stack, stores that stack
; pointer, loads the new one and unwinds the same frame. The frame layout (low to high) is struct
; switch_frame in scheduler.c: r15 r14 r13 r12 rbp rbx | rflags | return address.

bits 64
default rel

section .text
global simple_switch
global task_start
extern scheduler_finish_switch

; void simple_switch(uint64_t **save_rsp, uint64_t *new_rsp)
simple_switch:
    pushfq
    push    rbx
    push    rbp
    push    r12
    push    r13
    push    r14
    push    r15
    mov     [rdi], rsp
    mov     rsp, rsi
    pop     r15
    pop     r14
    pop     r13
    pop     r12
    pop     rbp
    pop     rbx
    popfq
    ret

; A new task "returns" here from simple_switch with its entry point in rbx and its flags in r12 (scheduler_make_context). rsp is as it would be on
; entry to a function (8 mod 16): the call needs 0 mod 16, and `entry` gets the same rsp back.
task_start:
    sub     rsp, 8
    call    scheduler_finish_switch
    add     rsp, 8
    push    r12                 ; the flags the task asked for (interrupts on for kernel threads)
    popfq
    jmp     rbx

section .note.GNU-stack noalloc noexec nowrite progbits
