/* ow_arch.c - Architecture interrupt-controller backend registry.
 *
 * Owns the static backend slot and the architecture selection.  The generic
 * IRQL layer (irql/ow_irql.c) only ever talks to the backend through the
 * operations in OW_IRQ_ARCH_BACKEND; the translation from logical IRQL levels to
 * interrupt-controller state is the backend's own responsibility.
 *
 * Architecture support status:
 *   - x86-64  : supported (real backend, logical level -> mask translation).
 *   - AArch64: backend not implemented (explicit unsupported).
 *   - Nova64  : backend not implemented (explicit unsupported, no fabricated
 *               Nova64 behaviour).
 */
#include "../inc/ow_arch.h"

static OW_IRQ_ARCH_BACKEND g_Backend;

const OW_IRQ_ARCH_BACKEND* OwIrqlBackend(void) {
    return &g_Backend;
}

const OW_IRQ_ARCH_BACKEND* OwArchGetBackend(uint32_t Architecture) {
    if (Architecture == OW_ARCH_X86_64) {
        return &g_Backend;
    }
    return (const OW_IRQ_ARCH_BACKEND*)0;
}

bool OwArchBackendSupported(uint32_t Architecture) {
    return (Architecture == OW_ARCH_X86_64);
}

OW_STATUS OwIrqlBackendInit(uint32_t Architecture) {
    if (Architecture == OW_ARCH_X86_64) {
        g_Backend.Architecture = OW_ARCH_X86_64;
        g_Backend.Supported = true;
        g_Backend.SetIrql = &OwIrqBackendX86SetIrql;
        g_Backend.GetIrql = &OwIrqBackendX86GetIrql;
        g_Backend.LockIrq = &OwIrqBackendX86LockIrq;
        g_Backend.UnlockIrq = &OwIrqBackendX86UnlockIrq;
    } else {
        g_Backend.Architecture = Architecture;
        g_Backend.Supported = false;
        g_Backend.SetIrql = &OwIrqBackendStubSetIrql;
        g_Backend.GetIrql = &OwIrqBackendStubGetIrql;
        g_Backend.LockIrq = &OwIrqBackendStubLockIrq;
        g_Backend.UnlockIrq = &OwIrqBackendStubUnlockIrq;
    }
    return g_Backend.Supported ? OW_SUCCESS : OW_ERR_UNSUPPORTED;
}

void OwIrqlBackendShutdown(void) {
    g_Backend.Supported = false;
    g_Backend.SetIrql = (OW_IRQ_BACKEND_SET_IRQL)0;
    g_Backend.GetIrql = (OW_IRQ_BACKEND_GET_IRQL)0;
    g_Backend.LockIrq = (OW_IRQ_BACKEND_LOCK_IRQ)0;
    g_Backend.UnlockIrq = (OW_IRQ_BACKEND_UNLOCK_IRQ)0;
}
