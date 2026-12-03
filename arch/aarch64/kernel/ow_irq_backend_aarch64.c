/* ow_irq_backend_aarch64.c - AArch64 interrupt-controller backend for IRQL.
 *
 * This is the AArch64 ("Arch64") counterpart of arch/ow_irq_backend_x86_64.c.
 * It implements the OW_IRQ_ARCH_BACKEND interface from inc/ow_arch.h so the
 * generic IRQL layer (irql/ow_irql.c) stays free of any interrupt-controller
 * instructions.
 *
 * Semantics (identical to the x86-64 backend, deliberately):
 *
 *   - Logical IRQL domain IRQL_MINIMUM..IRQL_MAXIMUM (inclusive, signed)
 *     maps onto a per-CPU shadow bitmap.  A context at level L has every
 *     priority >= L marked masked; SetIrql(L) installs that mask and
 *     GetIrql() reports the lowest masked priority (IRQL_MAXIMUM when nothing
 *     is masked).  This shadow mirrors the requested level; it is NOT a
 *     promise that hardware interrupts are individually gated - exactly as
 *     the x86-64 backend, it does not reprogram a GIC/APIC per level.
 *
 *   - LockIrq/UnlockIrq is the interrupt-enable critical section that makes a
 *     level change atomic with respect to interrupt entry.  On AArch64 this is
 *     PSTATE.DAIF.I masking:
 *
 *         LockIrq   : mrs xN, daif ; msr daifset, #2   (mask IRQ)
 *         UnlockIrq : msr daif,  xN                     (restore saved DAIF)
 *
 * Hardware instructions are only emitted when compiling for a real AArch64
 * target (__aarch64__).  The file has no other architecture dependency, so it
 * can also be linked on a non-AArch64 host purely to exercise the logical
 * shadow translation (the Linux "one implementation, per-ISA hooks" split);
 * on such hosts LockIrq/UnlockIrq degrade to no-ops because there is no
 * AArch64 PSTATE to touch.
 *
 * Freestanding C99: no libc, no allocation.
 */
#include "ow_arch.h"
#include "ow_irql.h"

#define OW_IRQL_DOMAIN_BYTES ((((uint32_t)(IRQL_MAXIMUM - IRQL_MINIMUM + 1)) + 7u) / 8u)
#define OW_IRQL_DOMAIN_LEVELS ((uint32_t)(IRQL_MAXIMUM - IRQL_MINIMUM + 1))

/* PSTATE.DAIF bit positions (as returned by `mrs xN, daif`). */
#define OW_AARCH64_DAIF_I_BIT   (1ull << 7)   /* IRQ masked */
#define OW_AARCH64_DAIF_F_BIT   (1ull << 6)   /* FIQ masked */
/* immediate for msr daifset/daifclr: bit1 == I (IRQ), bit0 == F (FIQ). */
#define OW_AARCH64_DAIFSET_IRQ  0x2u

static uint8_t OwIrqBackendAarch64Shadow[OW_ARCH_MAX_CPUS][OW_IRQL_DOMAIN_BYTES];
static uint64_t OwIrqBackendAarch64LockFlags = 0u;
static bool     OwIrqBackendAarch64Installed = false;

static void OwIrqBackendAarch64MaskAll(void) {
    uint32_t i;
    for (i = 0u; i < OW_IRQL_DOMAIN_BYTES; ++i) {
        OwIrqBackendAarch64Shadow[0][i] = 0xFFu;
    }
}

static void OwIrqBackendAarch64UnmaskAll(void) {
    uint32_t i;
    for (i = 0u; i < OW_IRQL_DOMAIN_BYTES; ++i) {
        OwIrqBackendAarch64Shadow[0][i] = 0u;
    }
}

static void OwIrqBackendAarch64MaskLevel(uint64_t Irql) {
    int32_t level;

    for (level = (int32_t)IRQL_MINIMUM; level <= (int32_t)IRQL_MAXIMUM; ++level) {
        uint32_t bit = (uint32_t)(level - (int32_t)IRQL_MINIMUM);
        if ((int64_t)level >= (int64_t)Irql) {
            OwIrqBackendAarch64Shadow[0][bit / 8u] = (uint8_t)(
                OwIrqBackendAarch64Shadow[0][bit / 8u] | (uint8_t)(1u << (bit % 8u)));
        } else {
            OwIrqBackendAarch64Shadow[0][bit / 8u] = (uint8_t)(
                OwIrqBackendAarch64Shadow[0][bit / 8u] & (uint8_t)~(uint8_t)(1u << (bit % 8u)));
        }
    }
}

/* ---- AArch64 PSTATE.DAIF primitives (real target only) ------------------- */
#if defined(__aarch64__)

static uint64_t OwIrqBackendAarch64DaifSaveAndMaskIrq(void) {
    uint64_t daif;
    __asm__ volatile ("mrs %0, daif" : "=r"(daif) : : "memory");
    __asm__ volatile ("msr daifset, %0" : : "i"(OW_AARCH64_DAIFSET_IRQ) : "memory");
    return daif;
}

static void OwIrqBackendAarch64DaifRestore(uint64_t daif) {
    __asm__ volatile ("msr daif, %0" : : "r"(daif) : "memory");
}

#else /* !__aarch64__ : host compile for logic testing; no PSTATE to touch. */

static uint64_t OwIrqBackendAarch64DaifSaveAndMaskIrq(void) { return 0u; }
static void OwIrqBackendAarch64DaifRestore(uint64_t daif) { (void)daif; }

#endif

/* ---- Backend operations (OW_IRQ_ARCH_BACKEND) ---------------------------- */

bool OwIrqBackendAarch64SetIrql(uint64_t Irql) {
    if (!OwIrqBackendAarch64Installed) {
        OwIrqBackendAarch64MaskAll();
        OwIrqBackendAarch64Installed = true;
    }
    if ((int64_t)Irql < (int64_t)IRQL_MINIMUM) {
        return false;
    }
    if ((int64_t)Irql > (int64_t)IRQL_MAXIMUM) {
        return false;
    }
    OwIrqBackendAarch64UnmaskAll();
    OwIrqBackendAarch64MaskLevel(Irql);
    return true;
}

uint64_t OwIrqBackendAarch64GetIrql(void) {
    int32_t level;

    if (!OwIrqBackendAarch64Installed) {
        OwIrqBackendAarch64MaskAll();
        OwIrqBackendAarch64Installed = true;
    }
    for (level = (int32_t)IRQL_MINIMUM; level <= (int32_t)IRQL_MAXIMUM; ++level) {
        uint32_t bit = (uint32_t)(level - (int32_t)IRQL_MINIMUM);
        if ((OwIrqBackendAarch64Shadow[0][bit / 8u] & (uint8_t)(1u << (bit % 8u))) != 0u) {
            return (uint64_t)level;
        }
    }
    return (uint64_t)IRQL_MAXIMUM;
}

void OwIrqBackendAarch64LockIrq(void) {
    OwIrqBackendAarch64LockFlags = OwIrqBackendAarch64DaifSaveAndMaskIrq();
}

void OwIrqBackendAarch64UnlockIrq(void) {
    OwIrqBackendAarch64DaifRestore(OwIrqBackendAarch64LockFlags);
}

/* Convenience query used by boot self-tests on real AArch64 hardware:
 * reports whether PSTATE.DAIF.I (IRQ masked) is currently set.  Always
 * available; returns false on non-AArch64 builds. */
bool OwIrqBackendAarch64IrqMasked(void) {
#if defined(__aarch64__)
    uint64_t daif;
    __asm__ volatile ("mrs %0, daif" : "=r"(daif) : : "memory");
    return (daif & OW_AARCH64_DAIF_I_BIT) != 0u;
#else
    return false;
#endif
}
