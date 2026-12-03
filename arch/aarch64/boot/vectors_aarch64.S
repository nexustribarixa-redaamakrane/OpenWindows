/* vectors_aarch64.S - AArch64 exception vector table (VBAR_EL1).
 *
 * AArch64 has a fixed 16-entry table, each entry 0x80 bytes, table 0x800
 * aligned.  Four groups of four (Synchronous / IRQ / FIQ / SError):
 *   - Current EL, SP_EL0
 *   - Current EL, SP_ELx
 *   - Lower EL, AArch64
 *   - Lower EL, AArch32
 *
 * Each entry saves GP registers, passes a vector id, calls the C handler
 * ow_aarch64_trap(uint64_t vector), restores, and `eret`s.  Until a full
 * AArch64 trap frame + IRQ dispatch is ported (see arch/aarch64/README.md),
 * the C handler is a reporter that prints and halts; it never returns.
 *
 * The C side installs this table with `msr vbar_el1`.
 */
    .section .text.vectors, "ax"
    .globl ow_aarch64_vectors
    .balign 0x800
ow_aarch64_vectors:

.macro VENTRY id
.balign 0x80
    stp     x29, x30, [sp, #-16]!
    stp     x0,  x1,  [sp, #-16]!
    stp     x2,  x3,  [sp, #-16]!
    mov     x0, #\id
    bl      ow_aarch64_trap
    /* ow_aarch64_trap does not return. */
    b       .
.endm

    /* Current EL with SP_EL0. */
    VENTRY 0   /* Synchronous   */
    VENTRY 1   /* IRQ           */
    VENTRY 2   /* FIQ           */
    VENTRY 3   /* SError        */
    /* Current EL with SP_ELx. */
    VENTRY 4   /* Synchronous   */
    VENTRY 5   /* IRQ           */
    VENTRY 6   /* FIQ           */
    VENTRY 7   /* SError        */
    /* Lower EL, AArch64. */
    VENTRY 8   /* Synchronous   */
    VENTRY 9   /* IRQ           */
    VENTRY 10  /* FIQ           */
    VENTRY 11  /* SError        */
    /* Lower EL, AArch32. */
    VENTRY 12  /* Synchronous   */
    VENTRY 13  /* IRQ           */
    VENTRY 14  /* FIQ           */
    VENTRY 15  /* SError        */

    .section .note.GNU-stack,"",%progbits
