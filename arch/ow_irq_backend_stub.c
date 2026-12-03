/* ow_irq_backend_stub.c - Explicit unsupported architecture backends.
 *
 * Nova64 ships the architecture-backend interface (see inc/ow_arch.h) but no
 * implementation yet, as do any unknown architectures.  (AArch64 now has a
 * real backend: arch/aarch64/kernel/ow_irq_backend_aarch64.c.)  Each stub
 * reports supported == false and every operation fails, so the build never
 * pretends to own interrupt-controller behaviour the target does not have.
 * Nova64 in particular must not gain a fabricated register/instruction set
 * before a real backend exists.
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
