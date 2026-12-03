/* arch/aarch64/include/asm/ow_irqflags.h
 *
 * Per-ISA interrupt-flag helpers, Linux `arch/<isa>/include/asm/irqflags.h`
 * style.  The common inc/ow_io.h exposes the portable ow_cli/ow_sti/
 * ow_irq_save/ow_irq_restore API; these are the raw AArch64 primitives.
 *
 * PSTATE.DAIF: bit9=D(bug) bit8=A(SError) bit7=I(RQ) bit6=F(IQ) when read.
 * msr daifset/daifclr immediate: bit3=D bit2=A bit1=I bit0=F.  IRQ == bit1 == 0x2.
 */
#ifndef OW_AARCH64_ASM_IRQFLAGS_H
#define OW_AARCH64_ASM_IRQFLAGS_H

#include <stdint.h>

#define OW_AARCH64_DAIF_D     (1ull << 9)
#define OW_AARCH64_DAIF_A     (1ull << 8)
#define OW_AARCH64_DAIF_I     (1ull << 7)
#define OW_AARCH64_DAIF_F     (1ull << 6)
#define OW_AARCH64_DAIFSET_I  0x2u   /* msr daifset, #2 */
#define OW_AARCH64_DAIFCLR_I  0x2u   /* msr daifclr, #2 */
#define OW_AARCH64_DAIF_ALL   0xfu

static inline uint64_t ow_aarch64_daif_read(void) {
    uint64_t v;
    __asm__ volatile ("mrs %0, daif" : "=r"(v) : : "memory");
    return v;
}

static inline void ow_aarch64_daif_write(uint64_t v) {
    __asm__ volatile ("msr daif, %0" : : "r"(v) : "memory");
}

static inline void ow_aarch64_irq_disable(void) { __asm__ volatile ("msr daifset, #2" : : : "memory"); }
static inline void ow_aarch64_irq_enable(void)  { __asm__ volatile ("msr daifclr, #2" : : : "memory"); }
static inline int  ow_aarch64_irqs_disabled(void) { return (ow_aarch64_daif_read() & OW_AARCH64_DAIF_I) != 0; }

#endif /* OW_AARCH64_ASM_IRQFLAGS_H */
