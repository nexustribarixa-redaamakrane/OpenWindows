/* boot_aarch64_mmtest.S - reset entry for the AArch64 subsystem test image. */
    .section .text.boot,"ax"
    .globl _start
    .globl ow_arch64_full_start
    .type _start,%function
_start:
ow_arch64_full_start:
    msr daifset, #0xf
    mrs x1, CurrentEL
    lsr x1, x1, #2
    cmp x1, #1
    b.ne .Lpark
    /* Enable FP/SIMD at EL1 so freestanding C (superunicode) can use FP regs. */
    mov x1, #(3 << 20)
    msr cpacr_el1, x1
    isb
    ldr x1, =__stack_top
    mov sp, x1
    ldr x1, =__bss_start
    ldr x2, =__bss_end
1:  cmp x1, x2
    b.hs 2f
    str xzr, [x1], #8
    b 1b
2:  bl ow_arch64_full_main
.Lpark:
    msr daifset, #0xf
    wfi
    b .Lpark
    .section .note.GNU-stack,"",%progbits
