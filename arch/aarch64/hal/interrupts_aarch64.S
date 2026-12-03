/* interrupts_aarch64.S - AArch64 ("Arch64") ISR entry stubs.  PER-ISA analog
 * of hal/interrupts.S (x86-64).
 *
 * Linux multi-ISA: this is arch/aarch64/hal/... replacing the x86-64
 * `pushq`/`iretq` + MS-x64 stubs.  Same exported symbol surface consumed by
 * hal/idt.c: OwIsr0..OwIsr32, OwIsr128, ow_generic_isr_entry.
 *
 * SCOPE / HONESTY: this provides per-ISA symbols that ASSEMBLE and LINK.  The
 * x86-64 `ow_hal_frame_t` register-bank layout differs from AArch64; a full
 * AArch64 trap frame matching OwHalCommonInterruptHandler, plus GIC interrupt
 * delivery and `svc` syscall routing, is NOT yet wired (see arch/aarch64/
 * README.md).  The minimal verified slice uses boot/vectors_aarch64.S instead.
 */
    .section .text

.macro ISR_STUB num
.balign 16
    .globl OwIsr\num
    .type  OwIsr\num, %function
OwIsr\num:
    b      ow_generic_isr_entry
.endm

/* CPU exception vectors 0-31 (subset idt.c references; rest padded). */
ISR_STUB 0
ISR_STUB 1
ISR_STUB 2
ISR_STUB 3
ISR_STUB 4
ISR_STUB 5
ISR_STUB 6
ISR_STUB 7
ISR_STUB 8
ISR_STUB 9
ISR_STUB 10
ISR_STUB 11
ISR_STUB 12
ISR_STUB 13
ISR_STUB 14
ISR_STUB 15
ISR_STUB 16
ISR_STUB 17
ISR_STUB 18
ISR_STUB 19
ISR_STUB 20
ISR_STUB 21
ISR_STUB 22
ISR_STUB 23
ISR_STUB 24
ISR_STUB 25
ISR_STUB 26
ISR_STUB 27
ISR_STUB 28
ISR_STUB 29
ISR_STUB 30
ISR_STUB 31
ISR_STUB 32     /* timer tick analog (x86 PIT IRQ0 / AArch64 generic timer) */
ISR_STUB 128    /* syscall gate analog; AArch64 would use `svc` */

.balign 16
    .globl ow_generic_isr_entry
    .type  ow_generic_isr_entry, %function
ow_generic_isr_entry:
    /* Save full GP context (AArch64 callee-saved + arg regs) on a stack frame. */
    stp     x29, x30, [sp, #-16]!
    stp     x27, x28, [sp, #-16]!
    stp     x25, x26, [sp, #-16]!
    stp     x23, x24, [sp, #-16]!
    stp     x21, x22, [sp, #-16]!
    stp     x19, x20, [sp, #-16]!
    stp     x17, x18, [sp, #-16]!
    stp     x15, x16, [sp, #-16]!
    stp     x13, x14, [sp, #-16]!
    stp     x11, x12, [sp, #-16]!
    stp     x9,  x10, [sp, #-16]!
    stp     x7,  x8,  [sp, #-16]!
    stp     x5,  x6,  [sp, #-16]!
    stp     x3,  x4,  [sp, #-16]!
    stp     x1,  x2,  [sp, #-16]!
    str     x0,       [sp, #-16]!

    /* x0 = frame ptr (like x86 mov %rsp,%rcx). */
    mov     x0, sp
    bl      OwHalCommonInterruptHandler

    /* Restore + return (handler is documented not to return; honest contract). */
    ldr     x0,       [sp], #16
    ldp     x1,  x2,  [sp], #16
    ldp     x3,  x4,  [sp], #16
    ldp     x5,  x6,  [sp], #16
    ldp     x7,  x8,  [sp], #16
    ldp     x9,  x10, [sp], #16
    ldp     x11, x12, [sp], #16
    ldp     x13, x14, [sp], #16
    ldp     x15, x16, [sp], #16
    ldp     x17, x18, [sp], #16
    ldp     x19, x20, [sp], #16
    ldp     x21, x22, [sp], #16
    ldp     x23, x24, [sp], #16
    ldp     x25, x26, [sp], #16
    ldp     x27, x28, [sp], #16
    ldp     x29, x30, [sp], #16
    eret

    .section .note.GNU-stack,"",%progbits
