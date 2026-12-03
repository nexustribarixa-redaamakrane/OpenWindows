/* ow_aarch64_frame.h - AArch64 ("Arch64") exception frame layout.
 *
 * Saved by hal/interrupts_aarch64.S on trap entry.  Shared between asm and C.
 * Nothing x86 (no RIP/CS/RFLAGS); AArch64 has ELR_EL1/SPSR_EL1/SP_ELx.
 */
#ifndef OW_AARCH64_FRAME_H
#define OW_AARCH64_FRAME_H

#include <stdint.h>

typedef struct ow_aarch64_frame {
    uint64_t x[31];      /* x0..x30 (x30 = LR)          */
    uint64_t sp;         /* SP at entry                 */
    uint64_t elr_el1;    /* return address (exception)  */
    uint64_t spsr_el1;   /* saved PSTATE                */
    uint64_t esr_el1;    /* exception syndrome          */
    uint64_t far_el1;    /* fault address               */
    uint64_t vector;     /* which vector fired          */
} ow_aarch64_frame_t;

/* ESR_EL1 exception class (EC) = bits[31:26]. */
#define OW_AARCH64_ESR_EC_SHIFT 26
#define OW_AARCH64_ESR_EC_MASK  0x3Full
#define OW_AARCH64_EC_SVC64     0x15ull   /* SVC from AArch64      */
#define OW_AARCH64_EC_DABT_LOW  0x24ull   /* data abort, lower EL  */
#define OW_AARCH64_EC_DABT_SAME 0x25ull   /* data abort, same EL   */
#define OW_AARCH64_EC_IABT_LOW  0x20ull   /* instr abort, lower EL */
#define OW_AARCH64_EC_IABT_SAME 0x21ull   /* instr abort, same EL  */

#endif /* OW_AARCH64_FRAME_H */
