/* boot_aarch64.S - AArch64 ("Arch64") reset entry.
 *
 * Linux-style per-ISA boot stub.  The linker script places this first in
 * .text.boot; QEMU's `virt` machine (or any AArch64 loader) jumps to _start
 * with the MMU off, D-cache off, interrupts in an unknown state.
 *
 * Responsibilities (mirroring what boot/boot.S + the x86-64 boot sector do for
 * x86-64, minus anything requiring a populated hardware environment):
 *   - mask all exceptions (PSTATE.DAIF = 0xF),
 *   - require EL1 (QEMU virt `-kernel` enters at EL1; EL dropping from EL2/EL3
 *     is a documented TODO, see arch/aarch64/README.md),
 *   - establish a stack,
 *   - zero .bss,
 *   - tail-call the C entry point ow_arch64_main().
 *
 * Symbol contract with the linker script: __stack_top, __bss_start, __bss_end.
 */
    .section .text.boot, "ax"
    .globl _start
    .type  _start, %function
_start:
    /* Mask Debug, SError, IRQ, FIQ. */
    msr     daifset, #0xf

    /* We expect EL1.  If a loader drops us at a higher EL, park: EL drop is
     * intentionally not fabricated here. */
    mrs     x1, CurrentEL
    lsr     x1, x1, #2
    cmp     x1, #1
    b.ne    .Lpark

    /* Stack. */
    ldr     x1, =__stack_top
    mov     sp, x1

    /* Clear .bss (8-byte granularity; linker aligns both ends to 8). */
    ldr     x1, =__bss_start
    ldr     x2, =__bss_end
.Lbss_clear:
    cmp     x1, x2
    b.hs    .Lbss_done
    str     xzr, [x1], #8
    b       .Lbss_clear
.Lbss_done:

    /* Enter C. */
    bl      ow_arch64_main

    /* If C returns, park. */
.Lpark:
    msr     daifset, #0xf
    wfi
    b       .Lpark

    .size _start, . - _start

    /* Keep a valid exception-return path target; nothing here. */
    .section .note.GNU-stack,"",%progbits
