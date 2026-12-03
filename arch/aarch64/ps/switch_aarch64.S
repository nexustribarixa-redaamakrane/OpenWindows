/* switch_aarch64.S - AArch64 ("Arch64") context-switch primitives.  PER-ISA
 * analog of ps/switch.S (x86-64 GNU as, long mode, MS-x64 ABI).
 *
 * Linux multi-ISA: arch/aarch64/ps replacing ps/switch.S.  Same exported
 * symbol surface consumed by ps/ps.c:
 *   ow_ps_capture_frame(ctx) / ow_ps_resume_thread(ctx) /
 *   ow_ps_switch(old,new) / ow_ps_cold_thread_entry
 *
 * SCOPE / HONESTY: provides per-ISA symbols that ASSEMBLE and LINK.  The
 * x86-64 OW_THREAD_CONTEXT (184-byte) register-bank layout is x86-specific;
 * an AArch64-native frame + full scheduler integration is NOT yet wired
 * (see arch/aarch64/README.md).  Not part of the verified minimal slice.
 * AAPCS64: x0=first arg, x1=second.
 */
    .section .text

/* ow_ps_capture_frame(OW_THREAD_CONTEXT* ctx) - save caller state; return. */
.balign 16
    .globl ow_ps_capture_frame
    .type  ow_ps_capture_frame, %function
ow_ps_capture_frame:
    /* Save callee-saved registers + return address into the context block. */
    stp     x19, x20, [x0, #0]
    stp     x21, x22, [x0, #16]
    stp     x23, x24, [x0, #32]
    stp     x25, x26, [x0, #48]
    stp     x27, x28, [x0, #64]
    stp     x29, x30, [x0, #80]
    mov     x1, sp
    str     x1, [x0, #96]        /* saved SP */
    ret

/* ow_ps_resume_thread(OW_THREAD_CONTEXT* ctx) - restore + return to ctx. */
.balign 16
    .globl ow_ps_resume_thread
    .type  ow_ps_resume_thread, %function
ow_ps_resume_thread:
    ldp     x19, x20, [x0, #0]
    ldp     x21, x22, [x0, #16]
    ldp     x23, x24, [x0, #32]
    ldp     x25, x26, [x0, #48]
    ldp     x27, x28, [x0, #64]
    ldp     x29, x30, [x0, #80]
    ldr     x1, [x0, #96]
    mov     sp, x1
    ret

/* ow_ps_switch(old, new) - capture old, resume new. */
.balign 16
    .globl ow_ps_switch
    .type  ow_ps_switch, %function
ow_ps_switch:
    stp     x19, x20, [x0, #0]
    stp     x21, x22, [x0, #16]
    stp     x23, x24, [x0, #32]
    stp     x25, x26, [x0, #48]
    stp     x27, x28, [x0, #64]
    stp     x29, x30, [x0, #80]
    mov     x2, sp
    str     x2, [x0, #96]
    mov     x0, x1
    b       ow_ps_resume_thread

/* ow_ps_cold_thread_entry - cold-thread bootstrap. */
.balign 16
    .globl ow_ps_cold_thread_entry
    .type  ow_ps_cold_thread_entry, %function
ow_ps_cold_thread_entry:
    /* x19 = thread ptr (x86 used r12); call thread entry then halt. */
    mov     x0, x19
    bl      ow_ps_cold_thread_trampoline
    wfi
    b       .

    .weak   ow_ps_cold_thread_trampoline
    .section .note.GNU-stack,"",%progbits
