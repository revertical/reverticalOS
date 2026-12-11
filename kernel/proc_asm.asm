; Cooperative context switch.
;
;   void proc_ctx_switch(u64 *save_rsp, u64 new_rsp)
;
; Saves the callee-saved registers on the current stack, stores the stack
; pointer through save_rsp, then loads new_rsp and returns into the other
; context.  The first switch into a fresh process lands on proc_trampoline,
; whose stack was seeded by stack_seed().

bits 64
default rel

global proc_ctx_switch
global proc_trampoline

extern proc_bootstrap

section .text
proc_ctx_switch:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov [rdi], rsp
    mov rsp, rsi
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret

proc_trampoline:
    xor ebp, ebp
    call proc_bootstrap
    ; proc_bootstrap never returns; park here if it ever does.
    hlt
    jmp $
