/* switch_aarch64.S - AArch64 ("Arch64") context-switch primitives.
 *
 * Per-ISA analog of ps/switch.S.  Matches inc/ow_ps.h `OW_THREAD_CONTEXT`
 * (184 bytes) field offsets; implements REAL AArch64 capture/restore, not a
 * placeholder.  AAPCS64: x0=old, x1=new.
 *
 * AArch64 has callee-saved x19..x28 + x29(FP) + x30(LR) + SP.  We store them
 * in OW_THREAD_CONTEXT.Gpr[] (which on x86 holds rax..r15; on AArch64 we use
 * the slots for AArch64 callee-saved state - per-ISA interpretation, sizes
 * and offsets unchanged so shared code still lays out the struct).
 *
 *   ResumeRsp  +0x00  -> saved SP
 *   Gpr[0..13] +0x08  -> x19,x20,x21,x22,x23,x24,x25,x26,x27,x28,x29,x30 (+2 spare)
 *   Rip        +0x90  -> return address (x30) / ELR
 *   Rflags     +0xA0  -> saved PSTATE (DAIF) for interrupt-safe restore
 *   RspSlot    +0xA8  -> SP (mirror ResumeRsp)
 *
 * OW_THREAD_CONTEXT total 184 bytes.
 */
    .section .text

.equ CTX_RESUME_RSP, 0x00
.equ CTX_GPR,        0x08
.equ CTX_RIP,        0x90
.equ CTX_RFLAGS,     0xA0
.equ CTX_RSPSLOT,    0xA8
.equ CTX_FP,         0xB8
.equ CTX_FPCR,       0xF8
.equ CTX_FPSR,       0x100
.equ CTX_SIZE,       264

/* ---- ow_ps_capture_frame(OW_THREAD_CONTEXT* ctx) ----------------------- */
.balign 16
    .globl ow_ps_capture_frame
    .type  ow_ps_capture_frame, %function
ow_ps_capture_frame:
    stp     x19, x20, [x0, #CTX_GPR + 0]
    stp     x21, x22, [x0, #CTX_GPR + 16]
    stp     x23, x24, [x0, #CTX_GPR + 32]
    stp     x25, x26, [x0, #CTX_GPR + 48]
    stp     x27, x28, [x0, #CTX_GPR + 64]
    stp     x29, x30, [x0, #CTX_GPR + 80]
    mov     x1, sp
    str     x1, [x0, #CTX_RESUME_RSP]
    str     x1, [x0, #CTX_RSPSLOT]
    /* return address = caller LR (x30). */
    str     x30, [x0, #CTX_RIP]
    /* capture PSTATE.DAIF. */
    mrs     x2, daif
    str     x2, [x0, #CTX_RFLAGS]
    /* save callee-saved SIMD/FP (d8-d15) + FPCR/FPSR */
    stp     d8,  d9,  [x0, #CTX_FP + 0]
    stp     d10, d11, [x0, #CTX_FP + 16]
    stp     d12, d13, [x0, #CTX_FP + 32]
    stp     d14, d15, [x0, #CTX_FP + 48]
    mrs     x2, fpcr
    str     x2, [x0, #CTX_FPCR]
    mrs     x2, fpsr
    str     x2, [x0, #CTX_FPSR]
    /* Voluntary/callee-saved context (not a trap-frame resume). */
    str     xzr, [x0, #0x98]
    ret

/* ---- ow_ps_resume_thread(OW_THREAD_CONTEXT* ctx) ----------------------- */
.balign 16
    .globl ow_ps_resume_thread
    .type  ow_ps_resume_thread, %function
ow_ps_resume_thread:
    /* Cs==1 => preempted/full-frame resume: ResumeRsp points at an
     * ow_aarch64_frame_t on the thread's kernel stack and Rip is
     * ow_aarch64_eret_restore.  Cs==0 => voluntary callee-saved resume. */
    ldr     x3, [x0, #0x98]          /* CTX_CS / mode flag */
    cbnz    x3, .Lresume_frame
    /* restore DAIF (interrupt-safe). */
    ldr     x2, [x0, #CTX_RFLAGS]
    msr     daif, x2
    ldr     x1, [x0, #CTX_RESUME_RSP]
    mov     sp, x1
    ldp     x19, x20, [x0, #CTX_GPR + 0]
    ldp     x21, x22, [x0, #CTX_GPR + 16]
    ldp     x23, x24, [x0, #CTX_GPR + 32]
    ldp     x25, x26, [x0, #CTX_GPR + 48]
    ldp     x27, x28, [x0, #CTX_GPR + 64]
    ldp     x29, x30, [x0, #CTX_GPR + 80]
    /* restore callee-saved SIMD/FP (d8-d15) + FPCR/FPSR */
    ldp     d8,  d9,  [x0, #CTX_FP + 0]
    ldp     d10, d11, [x0, #CTX_FP + 16]
    ldp     d12, d13, [x0, #CTX_FP + 32]
    ldp     d14, d15, [x0, #CTX_FP + 48]
    ldr     x2, [x0, #CTX_FPCR]
    msr     fpcr, x2
    ldr     x2, [x0, #CTX_FPSR]
    msr     fpsr, x2
    /* return to saved Rip. */
    ldr     x1, [x0, #CTX_RIP]
    br      x1
.Lresume_frame:
    /* Restore SP_EL0 for EL0-returning threads (harmless for EL1 resumes). */
    ldr     x3, [x0, #CTX_RSPSLOT]
    msr     sp_el0, x3
    ldr     x1, [x0, #CTX_RESUME_RSP]   /* frame ptr */
    ldr     x2, [x0, #CTX_RIP]          /* ow_aarch64_eret_restore */
    mov     x0, x1
    br      x2

/* ---- ow_ps_switch(old, new) -------------------------------------------- */
.balign 16
    .globl ow_ps_switch
    .type  ow_ps_switch, %function
ow_ps_switch:
    /* capture old (x0). */
    stp     x19, x20, [x0, #CTX_GPR + 0]
    stp     x21, x22, [x0, #CTX_GPR + 16]
    stp     x23, x24, [x0, #CTX_GPR + 32]
    stp     x25, x26, [x0, #CTX_GPR + 48]
    stp     x27, x28, [x0, #CTX_GPR + 64]
    stp     x29, x30, [x0, #CTX_GPR + 80]
    /* save callee-saved SIMD/FP (d8-d15) + FPCR/FPSR */
    stp     d8,  d9,  [x0, #CTX_FP + 0]
    stp     d10, d11, [x0, #CTX_FP + 16]
    stp     d12, d13, [x0, #CTX_FP + 32]
    stp     d14, d15, [x0, #CTX_FP + 48]
    mrs     x2, fpcr
    str     x2, [x0, #CTX_FPCR]
    mrs     x2, fpsr
    str     x2, [x0, #CTX_FPSR]
    mov     x2, sp
    str     x2, [x0, #CTX_RESUME_RSP]
    str     x2, [x0, #CTX_RSPSLOT]
    str     x30, [x0, #CTX_RIP]         /* return after ow_ps_switch */
    mrs     x3, daif
    str     x3, [x0, #CTX_RFLAGS]
    /* Voluntary switch: clear frame-resume marker so resume uses callee-saved path. */
    str     xzr, [x0, #0x98]
    /* resume new (x1). */
    mov     x0, x1
    b       ow_ps_resume_thread

/* ---- ow_ps_cold_thread_entry ------------------------------------------- */
.balign 16
    .globl ow_ps_cold_thread_entry
    .type  ow_ps_cold_thread_entry, %function
ow_ps_cold_thread_entry:
    mov     x0, x19             /* thread ptr */
    bl      OwPsThreadBootstrap
    /* OwPsThreadBootstrap must not return; belt-and-braces: */
1:  wfi
    b       1b
    .section .note.GNU-stack,"",%progbits
