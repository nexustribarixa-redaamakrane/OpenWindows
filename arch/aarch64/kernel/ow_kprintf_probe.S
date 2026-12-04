/* ow_kprintf_probe.S - TEMPORARY AArch64 diagnostic trampoline (verified, ABI-correct).
 * ow_kprintf (variadic) -> emit independent raw-PL011 [T03] -> tail-call
 * ow_kprintf_impl with original args + LR + SP restored.  No recursion into
 * ow_kprintf; uses ow_arch64_trace (noinline, raw MMIO, doesn't touch args).
 */
    .section .text
    .globl ow_kprintf
    .type  ow_kprintf, %function
ow_kprintf:
    sub     sp, sp, #112
    stp     x29, x30, [sp, #0]      /* saved LR */
    stp     x0,  x1,  [sp, #16]
    stp     x2,  x3,  [sp, #32]
    stp     x4,  x5,  [sp, #48]
    stp     x6,  x7,  [sp, #64]
    str     x8,       [sp, #80]
    mov     x29, sp
    /* save x1..x7 for varargs too (impl saves them; we restore anyway) */
    adrp    x0, .Lt03
    add     x0, x0, :lo12:.Lt03
    bl      ow_arch64_trace
    ldp     x0,  x1,  [sp, #16]
    ldp     x2,  x3,  [sp, #32]
    ldp     x4,  x5,  [sp, #48]
    ldp     x6,  x7,  [sp, #64]
    ldr     x8,       [sp, #80]
    ldp     x29, x30, [sp, #0]
    add     sp, sp, #112
    b       ow_kprintf_impl
    .section .rodata
.Lt03:
    .asciz "[T03] ENTER ow_kprintf\n"
    .section .note.GNU-stack,"",%progbits
