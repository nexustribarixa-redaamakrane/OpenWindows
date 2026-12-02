/* ow_irq_backend_stub.c - Explicit unsupported architecture backends.
 *
 * AArch64 and Nova64 ship the architecture-backend interface (see inc/ow_arch.h)
 * but no implementation yet.  Each backend reports supported == false and every
 * operation fails, so the build never pretends to own interrupt-controller
 * behaviour the target does not have.  Nova64 in particular must not gain a
 * fabricated register/instruction set before a real backend exists.
 */
#include "../inc/ow_arch.h"

bool OwIrqBackendStubSetIrql(uint64_t Irql) {
    (void)Irql;
    return false;
}

uint64_t OwIrqBackendStubGetIrql(void) {
    return (uint64_t)0;
}

void OwIrqBackendStubLockIrq(void) {
}

void OwIrqBackendStubUnlockIrq(void) {
}
