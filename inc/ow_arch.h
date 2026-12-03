/* ow_arch.h - Architecture interrupt-controller backend interface
 *
 * Generic interrupt-priority management (IRQL) must not contain
 * architecture-specific interrupt-controller instructions.  The hardware
 * translation lives behind the backend selected for the build:
 *
 *   - OW_ARCH_X86_64 : supported (real backend: logical IRQL level -> interrupt
 *                     mask + IF critical section).
 *   - OW_ARCH_AARCH64: supported (real backend: logical IRQL level -> shadow
 *                     translation + PSTATE.DAIF.I critical section; see
 *                     arch/aarch64/kernel/ow_irq_backend_aarch64.c).
 *   - OW_ARCH_NOVA64 : backend not implemented (explicit unsupported, no
 *                     fabricated Nova64 behaviour).
 *
 * The Nova64 backend is an explicit stub: it reports supported == false and
 * every operation fails, so the build never pretends to own interrupt-controller
 * behaviour the target does not have.
 *
 * Multi-ISA layout (Linux arch/ approach): this header is the common,
 * architecture-neutral contract shared by every ISA; each ISA provides its own
 * implementation in arch/<isa>/, and per-ISA instruction helpers live in
 * arch/<isa>/include/asm/ and inc/ow_io.h.  The build selects the active ISA
 * with OW_ARCH (default OW_ARCH_X86_64), mirroring Linux's ARCH=.
 */
#ifndef OW_ARCH_H
#define OW_ARCH_H

#include "ow_types.h"
#include <stdint.h>
#include <stdbool.h>

/* ---- Architecture identifiers ------------------------------------------------ */
#define OW_ARCH_X86_64   1u
#define OW_ARCH_AARCH64  2u
#define OW_ARCH_NOVA64   3u
#define OW_ARCH_COUNT     3u

/* Active instruction-set architecture for this build (Linux ARCH= equivalent).
 * Defaults to x86-64; an AArch64 build defines OW_ARCH=OW_ARCH_AARCH64. */
#ifndef OW_ARCH
#define OW_ARCH OW_ARCH_X86_64
#endif

/* Backend capacity ceiling for per-CPU shadow state. */
#define OW_ARCH_MAX_CPUS  8u

typedef bool (*OW_IRQ_BACKEND_SET_IRQL)(uint64_t Irql);
typedef uint64_t (*OW_IRQ_BACKEND_GET_IRQL)(void);
typedef void (*OW_IRQ_BACKEND_LOCK_IRQ)(void);
typedef void (*OW_IRQ_BACKEND_UNLOCK_IRQ)(void);

typedef struct _OW_IRQ_ARCH_BACKEND {
    uint32_t                 Architecture;
    bool                    Supported;
    OW_IRQ_BACKEND_SET_IRQL SetIrql;
    OW_IRQ_BACKEND_GET_IRQL GetIrql;
    OW_IRQ_BACKEND_LOCK_IRQ LockIrq;
    OW_IRQ_BACKEND_UNLOCK_IRQ UnlockIrq;
} OW_IRQ_ARCH_BACKEND;

/* The backend serving the current build.  Static storage; the value is only
 * meaningful between OwIrqlBackendInit() and OwIrqlBackendShutdown(). */
extern const OW_IRQ_ARCH_BACKEND* OwIrqlBackend(void);

/* Resolve the backend for an architecture.  Returns a pointer to a static
 * backend slot, or NULL when no implementation is available for the target. */
const OW_IRQ_ARCH_BACKEND* OwArchGetBackend(uint32_t Architecture);

/* True when an interrupt-controller backend is implemented for the target. */
bool OwArchBackendSupported(uint32_t Architecture);

/* Install the backend for the build's default architecture.  Returns
 * OW_SUCCESS, or OW_ERR_UNSUPPORTED when no backend exists for the
 * selected architecture. */
OW_STATUS OwIrqlBackendInit(uint32_t Architecture);

/* Release the backend.  Idempotent. */
void OwIrqlBackendShutdown(void);

/* x86-64 backend operations (logical IRQL level -> interrupt mask + IF). */
bool OwIrqBackendX86SetIrql(uint64_t Irql);
uint64_t OwIrqBackendX86GetIrql(void);
void OwIrqBackendX86LockIrq(void);
void OwIrqBackendX86UnlockIrq(void);

/* AArch64 backend operations (logical IRQL level -> shadow translation +
 * PSTATE.DAIF.I critical section; arch/aarch64/kernel/ow_irq_backend_aarch64.c).
 * Set/Get are pure C; Lock/Unlock emit `mrs daif`/`msr daif*` only when
 * compiling for a real AArch64 target. */
bool OwIrqBackendAarch64SetIrql(uint64_t Irql);
uint64_t OwIrqBackendAarch64GetIrql(void);
void OwIrqBackendAarch64LockIrq(void);
void OwIrqBackendAarch64UnlockIrq(void);
bool OwIrqBackendAarch64IrqMasked(void);

/* Stub backend operations (architectures without a backend yet). */
bool OwIrqBackendStubSetIrql(uint64_t Irql);
uint64_t OwIrqBackendStubGetIrql(void);
void OwIrqBackendStubLockIrq(void);
void OwIrqBackendStubUnlockIrq(void);

#endif /* OW_ARCH_H */
