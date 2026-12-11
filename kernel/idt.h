#ifndef RVOS_IDT_H
#define RVOS_IDT_H

#include "types.h"

/* Frame as isr.asm builds it in long mode: the stub pushes vector (and a
   zero error code for exceptions the CPU does not push one for), then the 15
   general registers, so rsp points at r15.  These are 64-bit slots; the
   panic screen prints the low halves. */
typedef struct {
    u64 r15, r14, r13, r12, r11, r10, r9, r8;
    u64 rbp, rdi, rsi, rdx, rcx, rbx, rax;
    u64 vector, error, rip, cs, rflags, rsp, ss;
} ExceptionFrame;

void idt_init(void);

#endif
