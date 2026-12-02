/* ow_irq_backend_x86_64.c - x86-64 interrupt-controller backend for IRQL.
 *
 * The backend owns the translation from the logical host IRQL domain
 * (IRQL_MINIMUM..IRQL_MAXIMUM) into the interrupt mask the x86-64 interrupt
 * controller needs, plus the interrupt-enable (IF) critical section used to make
 * a level change atomic with respect to interrupt entry.
 *
 * The logical level -> mask mapping lives here, in the backend, as a shadow
 * bitmap over the logical IRQL domain.  The generic IRQL layer (irql/ow_irql.c)
 * never contains interrupt-controller instructions and never touches the
 * controller directly - it goes through this backend.
 *
 * Semantics: a context at level L has every interrupt priority >= L masked
 * (blocked).  SetIrql(L) installs that mask; GetIrql reports the current level,
 * i.e. the lowest masked priority (IRQL_MAXIMUM when nothing is masked).
 */
#include "../inc/ow_arch.h"
#include "../inc/ow_irql.h"
#include "../inc/ow_io.h"

#define OW_IRQL_DOMAIN_BYTES ((((uint32_t)(IRQL_MAXIMUM - IRQL_MINIMUM + 1)) + 7u) / 8u)
#define OW_IRQL_DOMAIN_LEVELS ((uint32_t)(IRQL_MAXIMUM - IRQL_MINIMUM + 1))

static uint8_t OwIrqBackendShadow[OW_ARCH_MAX_CPUS][OW_IRQL_DOMAIN_BYTES];
static uint64_t OwIrqBackendLockFlags = 0u;
static bool    OwIrqBackendInstalled = false;

static void OwIrqBackendMaskAll(void) {
    uint32_t i;
    for (i = 0u; i < OW_IRQL_DOMAIN_BYTES; ++i) {
        OwIrqBackendShadow[0][i] = 0xFFu;
    }
}

static void OwIrqBackendUnmaskAll(void) {
    uint32_t i;
    for (i = 0u; i < OW_IRQL_DOMAIN_BYTES; ++i) {
        OwIrqBackendShadow[0][i] = 0u;
    }
}

static void OwIrqBackendMaskLevel(uint64_t Irql) {
    int32_t level;

    for (level = (int32_t)IRQL_MINIMUM; level <= (int32_t)IRQL_MAXIMUM; ++level) {
        uint32_t bit = (uint32_t)(level - (int32_t)IRQL_MINIMUM);
        if ((int64_t)level >= (int64_t)Irql) {
            OwIrqBackendShadow[0][bit / 8u] = (uint8_t)(
                OwIrqBackendShadow[0][bit / 8u] | (uint8_t)(1u << (bit % 8u)));
        } else {
            OwIrqBackendShadow[0][bit / 8u] = (uint8_t)(
                OwIrqBackendShadow[0][bit / 8u] & (uint8_t)~(uint8_t)(1u << (bit % 8u)));
        }
    }
}

bool OwIrqBackendX86SetIrql(uint64_t Irql) {
    if (!OwIrqBackendInstalled) {
        OwIrqBackendMaskAll();
        OwIrqBackendInstalled = true;
    }
    if ((int64_t)Irql < (int64_t)IRQL_MINIMUM) {
        return false;
    }
    if ((int64_t)Irql > (int64_t)IRQL_MAXIMUM) {
        return false;
    }
    OwIrqBackendUnmaskAll();
    OwIrqBackendMaskLevel(Irql);
    return true;
}

uint64_t OwIrqBackendX86GetIrql(void) {
    int32_t level;

    if (!OwIrqBackendInstalled) {
        OwIrqBackendMaskAll();
        OwIrqBackendInstalled = true;
    }
    for (level = (int32_t)IRQL_MINIMUM; level <= (int32_t)IRQL_MAXIMUM; ++level) {
        uint32_t bit = (uint32_t)(level - (int32_t)IRQL_MINIMUM);
        if ((OwIrqBackendShadow[0][bit / 8u] & (uint8_t)(1u << (bit % 8u))) != 0u) {
            return (uint64_t)level;
        }
    }
    return (uint64_t)IRQL_MAXIMUM;
}

void OwIrqBackendX86LockIrq(void) {
    OwIrqBackendLockFlags = ow_irq_save();
}

void OwIrqBackendX86UnlockIrq(void) {
    ow_irq_restore(OwIrqBackendLockFlags);
}
