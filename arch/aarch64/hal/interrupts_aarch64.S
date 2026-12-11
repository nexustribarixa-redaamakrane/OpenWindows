/* interrupts_aarch64.S - AArch64 ("Arch64") exception vector table + dispatch.
 *
 * Linux multi-ISA per-ISA analog of hal/interrupts.S (x86-64).  REAL: installs
 * a complete VBAR_EL1 table, saves full GP context + ELR_EL1/SPSR_EL1/
 * ESR_EL1/FAR_EL1/SP, dispatches into C, restores, `eret`.
 *
 * Correct preservation: caller x8/x9 saved BEFORE any scratch use; vector id
 * communicated in a dedicated frame slot (never in a clobbered GP reg).
 *
 * Frame layout: see include/asm/ow_aarch64_frame.h.  x86 ow_hal_frame_t separate.
 */
    .section .text

.equ FRAME_SIZE, 0x140
/* frame slots */
.equ F_X0,      0
.equ F_X8,      64
.equ F_X9,      72
.equ F_X28,     224
.equ F_X29,     232
.equ F_X30,     240
.equ F_SP,      248
.equ F_ELR,     256
.equ F_SPSR,    264
.equ F_ESR,     272
.equ F_FAR,     280
.equ F_VECTOR,  288

/* ---- vector table (VBAR_EL1, 0x800 aligned, 16 x 0x80) ----------------- */
.macro VECTOR_ENTRY num
.balign 0x80
    sub     sp, sp, #FRAME_SIZE
    stp     x8, x9, [sp, #F_X8]      /* save caller x8,x9 before scratch */
    mov     x9, #\num                /* scratch */
    str     x9, [sp, #F_VECTOR]
    b       trap_common
.endm

    .balign 0x800
    .globl ow_aarch64_vectors
    .type  ow_aarch64_vectors, %function
ow_aarch64_vectors:
    VECTOR_ENTRY 0
    VECTOR_ENTRY 1
    VECTOR_ENTRY 2
    VECTOR_ENTRY 3
    VECTOR_ENTRY 4
    VECTOR_ENTRY 5
    VECTOR_ENTRY 6
    VECTOR_ENTRY 7
    VECTOR_ENTRY 8
    VECTOR_ENTRY 9
    VECTOR_ENTRY 10
    VECTOR_ENTRY 11
    VECTOR_ENTRY 12
    VECTOR_ENTRY 13
    VECTOR_ENTRY 14
    VECTOR_ENTRY 15

/* ---- common trap entry: frame allocated + x8/x9 + F_VECTOR saved ------- */
trap_common:
    stp     x0,  x1,  [sp, #F_X0 + 0]
    stp     x2,  x3,  [sp, #F_X0 + 16]
    stp     x4,  x5,  [sp, #F_X0 + 32]
    stp     x6,  x7,  [sp, #F_X0 + 48]
    /* x8,x9 already saved */
    stp     x10, x11, [sp, #F_X0 + 80]
    stp     x12, x13, [sp, #F_X0 + 96]
    stp     x14, x15, [sp, #F_X0 + 112]
    stp     x16, x17, [sp, #F_X0 + 128]
    stp     x18, x19, [sp, #F_X0 + 144]
    stp     x20, x21, [sp, #F_X0 + 160]
    stp     x22, x23, [sp, #F_X0 + 176]
    stp     x24, x25, [sp, #F_X0 + 192]
    stp     x26, x27, [sp, #F_X0 + 208]
    stp     x28, x29, [sp, #F_X28]
    str     x30,      [sp, #F_X30]

    add     x10, sp, #FRAME_SIZE
    str     x10,      [sp, #F_SP]
    mrs     x11, elr_el1
    str     x11,      [sp, #F_ELR]
    mrs     x12, spsr_el1
    str     x12,      [sp, #F_SPSR]
    /* If exception came from EL0, save SP_EL0 as the user SP. */
    and     x10, x12, #0xF
    cbnz    x10, .Lsp_from_kernel
    mrs     x10, sp_el0
    str     x10, [sp, #F_SP]
.Lsp_from_kernel:
    mrs     x13, esr_el1
    str     x13,      [sp, #F_ESR]
    mrs     x14, far_el1
    str     x14,      [sp, #F_FAR]

    mov     x0, sp
    ldr     x16, [sp, #F_VECTOR]
    and     x17, x16, #3
    cmp     x17, #1
    b.eq    .Ldispatch_irq
    cmp     x17, #2
    b.eq    .Ldispatch_fiq
    cmp     x17, #3
    b.eq    .Ldispatch_serror
    bl      ow_aarch64_sync_handler
    b       .Lrestore
.Ldispatch_irq:
    bl      ow_aarch64_irq_dispatch_frame
    b       .Lrestore
.Ldispatch_fiq:
    bl      ow_aarch64_fiq
    b       .Lrestore
.Ldispatch_serror:
    bl      ow_aarch64_serror
    b       .Lrestore

/* Restore+eret from frame pointed to by SP (normal trap return path). */
.Lrestore:
    mov     x0, sp
    /* fallthrough */
    .globl  ow_aarch64_eret_restore
    .type   ow_aarch64_eret_restore, %function
ow_aarch64_eret_restore:
    /* x0 = frame pointer.  Release frame slot by moving SP past it (correct for
     * both normal trap return where x0==sp and scheduler resume where x0 is the
     * saved frame on the target thread's kernel stack). */
    add     sp, x0, #FRAME_SIZE
    ldr     x11, [x0, #F_ELR]
    msr     elr_el1, x11
    ldr     x12, [x0, #F_SPSR]
    msr     spsr_el1, x12
    ldp     x2,  x3,  [x0, #F_X0 + 16]
    ldp     x4,  x5,  [x0, #F_X0 + 32]
    ldp     x6,  x7,  [x0, #F_X0 + 48]
    ldp     x8,  x9,  [x0, #F_X8]
    ldp     x10, x11, [x0, #F_X0 + 80]
    ldp     x12, x13, [x0, #F_X0 + 96]
    ldp     x14, x15, [x0, #F_X0 + 112]
    ldp     x16, x17, [x0, #F_X0 + 128]
    ldp     x18, x19, [x0, #F_X0 + 144]
    ldp     x20, x21, [x0, #F_X0 + 160]
    ldp     x22, x23, [x0, #F_X0 + 176]
    ldp     x24, x25, [x0, #F_X0 + 192]
    ldp     x26, x27, [x0, #F_X0 + 208]
    ldp     x28, x29, [x0, #F_X28]
    ldr     x30,      [x0, #F_X30]
    /* restore x0,x1 last */
    ldp     x0,  x1,  [x0, #F_X0 + 0]
    eret

/* ---- hal/idt.c compatibility symbols (reuse same entry) ---------------- */
.macro ISR_STUB num
.balign 16
    .globl OwIsr\num
    .type  OwIsr\num, %function
OwIsr\num:
    sub     sp, sp, #FRAME_SIZE
    stp     x8, x9, [sp, #F_X8]
    mov     x9, #\num
    str     x9, [sp, #F_VECTOR]
    b       trap_common
.endm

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
ISR_STUB 32
ISR_STUB 128

.balign 16
    .globl ow_generic_isr_entry
    .type  ow_generic_isr_entry, %function
ow_generic_isr_entry:
    /* assume caller already allocated frame + set F_VECTOR; join common */
    b       trap_common

    .section .note.GNU-stack,"",%progbits
