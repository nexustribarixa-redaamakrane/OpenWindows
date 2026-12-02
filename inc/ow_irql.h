/* ow_irql.h - OpenWindows native Interrupt Request Level (IRQL) API
 *
 * IRQL is the host-kernel interrupt and execution-priority system.  It is a
 * *logical* priority abstraction owned by the OpenWindows host kernel: it
 * describes, per CPU execution context, how the kernel may interrupt itself and
 * whether the current context may block.
 *
 * Design boundary (never cross it):
 *   - IRQL belongs to the host kernel.  It is the native interrupt/execution
 *     priority context used by host interrupt handlers and by host-kernel
 *     privileged subsystems.
 *   - KIRQL (see ow_kirql.h) belongs to individual application-kernel execution
 *     contexts and is mediated by KDB.  The two are separate priority domains:
 *     a KIRQL value is never an IRQL value and a KIRQL change never touches host
 *     IRQL state.
 *
 * Levels are a pure integer domain, not a claim about hardware priority
 * encoding: the mapping from a logical level to interrupt-mask hardware is done
 * by the architecture backend (see ow_arch.h) and may be absent on some targets.
 *
 * Blocking policy: blocking (sleep, blocking wait, blocking mutex, blocking I/O,
 * pageable-memory access) is prohibited while the executing context is at or
 * above the blocking threshold IRQL_NO_BLOCK (16).  The check is a predicate
 * (KeCanBlockAtCurrentIrql), never an implicit termination of the context.
 */
#ifndef OW_IRQL_H
#define OW_IRQL_H

#include "ow_types.h"
#include "ow_arch.h"
#include <stdint.h>
#include <stdbool.h>

/* Per-level stable names for every integer in the domain (generated). */
#include "ow_irql_levels.h"

/* Interrupt Request Level: 16-bit logical priority of the host kernel.
 * Representable domain: IRQL_MINIMUM..IRQL_MAXIMUM inclusive. */
typedef int16_t IRQL;

/* Host-kernel IRQL domain. */
#define IRQL_MINIMUM       (-64)
#define IRQL_MAXIMUM       256
#define IRQL_NO_BLOCK      16

/* Number of representable IRQL levels (inclusive of both endpoints). */
#define IRQL_LEVEL_COUNT   (IRQL_MAXIMUM - IRQL_MINIMUM + 1)

/* Maximum number of outstanding (nested) IRQL raises in one context. */
#define IRQL_MAX_NESTING   8u

/* Per-context nesting frame.  `Sequence` identifies the raise that created the
 * frame; `KeLowerIrql` refuses to restore through anything but the outstanding
 * frame, which is what makes nesting, out-of-order and stale restoration
 * detectable instead of silently repaired. */
typedef struct _IRQL_STATE {
    IRQL       Level;      /* level the context restores to               */
    uint32_t   ContextId;  /* originating execution context (CPU id)      */
    uint32_t   Sequence;   /* nesting token issued by the raise          */
    uint32_t   RefCount;   /* outstanding raises in the chain at this level */
} IRQL_STATE;

/* ---- Queries -------------------------------------------------------------- */

/* The effective IRQL of the currently executing host context. */
IRQL KeGetCurrentIrql(void);

/* The highest IRQL level reached in the current context's raise chain. */
IRQL KeGetHighestIrql(void);

/* The base level of the current context's raise chain (the level the context
 * returns to when its outermost raise is matched).  Equals the current level
 * while no nested raise is outstanding. */
IRQL KeGetLowestIrql(void);

/* True when Level lies inside the host IRQL domain. */
bool KeIsIrqlValid(IRQL Level);
/* True when the current context may block (sleep / wait / mutex / I/O / pageable
 * access).  Blocking is prohibited at IRQL >= IRQL_NO_BLOCK. */
bool KeCanBlockAtCurrentIrql(void);

/* ---- Raise / lower -------------------------------------------------------- */

/* Raise the current context to NewLevel, preserving the previous level in
 * *OldState.  Returns OW_SUCCESS, or the matching OW_ERR_* when the request is
 * invalid, the transition is invalid, the context is not initialised, the
 * architecture backend cannot express the level, or OldState is null.
 *
 * The previous level is only written into *OldState on a validated raise. */
OW_STATUS KeRaiseIrql(IRQL NewLevel, IRQL_STATE *OldState);

/* Lower the current context back to the level recorded in *OldState, provided
 * that *OldState is the outstanding raise frame of this context (restoration
 * order and token ownership are validated; a stale or out-of-order frame is
 * refused with OW_ERR_IRQL_INVALID_RESTORE / OW_ERR_IRQL_ORDER_VIOLATION).
 * Nothing is lowered when the check fails. */
OW_STATUS KeLowerIrql(IRQL_STATE *OldState);

/* ---- Subsystem lifecycle -------------------------------------------------- */

/* Install the architecture backend, then initialise the host IRQL state and the
 * application-KIRQL state.  OwIrqlBackendInit() must run first; each engine is
 * idempotent and refuses use before it has been initialised. */
OW_STATUS   OwIrqlBackendInit(uint32_t Architecture);
OW_STATUS   OwIrqlInitialize(void);
void        OwIrqlShutdown(void);

/* ---- Architecture backend hook ------------------------------------------- */

/* The architecture interrupt-controller backend serving this build (see
 * inc/ow_arch.h).  Implemented by the architecture backend selected at boot;
 * NULL before OwIrqlBackendInit() runs. */
const OW_IRQ_ARCH_BACKEND* OwIrqlBackend(void);

/* Snapshot (ContextId) / restore helpers used by the scheduler and by context
 * migration.  ContextId identifies the CPU execution context the state belongs
 * to; the scheduler passes the thread context it is about to leave/enter. */
OW_STATUS OwIrqlContextSave(uint32_t ContextId, IRQL_STATE *OutState);
OW_STATUS OwIrqlContextRestore(uint32_t ContextId, const IRQL_STATE *InState);

/* Select the CPU execution context whose IRQL the calls below operate on.  The
 * scheduler calls this on a context switch; 0 is the boot CPU. */
uint32_t OwIrqlGetCurrentContextId(void);
void     OwIrqlSetCurrentContextId(uint32_t ContextId);

#endif /* OW_IRQL_H */
