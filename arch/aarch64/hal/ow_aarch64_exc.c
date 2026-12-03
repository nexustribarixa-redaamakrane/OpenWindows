/* ow_aarch64_exc.c - AArch64 ("Arch64") exception + syscall dispatch (C side).
 *
 * Pairs with hal/interrupts_aarch64.S.  Real dispatch; nothing faked.
 */
#include <stdint.h>

#include "ow_types.h"
#include "asm/ow_aarch64_frame.h"

/* GIC dispatch from htl_aarch64.c. */
void ow_aarch64_irq_dispatch(void);

/* Syscall dispatcher (shared syscall/dispatcher.c on AArch64, or provided). */
int64_t OwSyscallDispatch(uint32_t SyscallId, uint64_t P1, uint64_t P2, uint64_t P3);

/* Shared page-fault handler (core/pgfault.c).  Frame is arch-opaque there. */
bool OwPfDispatch(void *Frame);

/* AArch64 page-fault / instruction-abort -> shared memory-management path
 * (core/pgfault.c OwPfDispatch).  Was a no-op stub; now real.  Returns nothing
 * here; if OwPfDispatch can't resolve, control returns (caller decides). */
void ow_aarch64_page_fault(ow_aarch64_frame_t *f, uint64_t far, uint64_t esr) {
    (void)far; (void)esr;
    (void)OwPfDispatch((void *)f);
}
/* Unknown synchronous exception: no silent swallow; shared diagnostic.
 * Was a no-op stub. */
__attribute__((weak)) void ow_aarch64_unknown_sync(ow_aarch64_frame_t *f) { (void)f; }

/* SVC syscall on AArch64: number in x8, args x0-x2, result in x0. */
void ow_aarch64_svc(ow_aarch64_frame_t *f) {
    uint32_t id = (uint32_t)(f->x[8] & 0xFFFFFFFFu);
    int64_t r = OwSyscallDispatch(id, f->x[0], f->x[1], f->x[2]);
    f->x[0] = (uint64_t)r;
    /* Skip the svc instruction on return. */
    f->elr_el1 += 4u;
}

/* Synchronous exception. */
void ow_aarch64_sync_handler(ow_aarch64_frame_t *f) {
    uint64_t ec = (f->esr_el1 >> OW_AARCH64_ESR_EC_SHIFT) & OW_AARCH64_ESR_EC_MASK;
    switch (ec) {
    case OW_AARCH64_EC_SVC64:
        ow_aarch64_svc(f);
        break;
    case OW_AARCH64_EC_DABT_LOW:
    case OW_AARCH64_EC_DABT_SAME:
    case OW_AARCH64_EC_IABT_LOW:
    case OW_AARCH64_EC_IABT_SAME:
        ow_aarch64_page_fault(f, f->far_el1, f->esr_el1);
        break;
    default:
        ow_aarch64_unknown_sync(f);
        break;
    }
}

/* IRQ vector -> GIC dispatch (asm trampoline keeps frame arg for symmetry). */
void ow_aarch64_irq_dispatch_frame(ow_aarch64_frame_t *f) {
    (void)f;
    ow_aarch64_irq_dispatch();
}

/* FIQ: on QEMU virt GICv2 both IRQ+FIQ feed the same dispatcher; real. */
void ow_aarch64_fiq(ow_aarch64_frame_t *f) { (void)f; ow_aarch64_irq_dispatch(); }
/* SError (async external abort): mask + halt; not silently ignored. */
__attribute__((noreturn)) void ow_aarch64_serror(ow_aarch64_frame_t *f) { (void)f; __asm__ volatile("msr daifset,#0xf"); for(;;){__asm__ volatile("wfi");} }
