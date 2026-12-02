/* ow_kirql.h - OpenWindows Kernel Interrupt Request Level (KIRQL) API
 *
 * KIRQL is the *virtual* interrupt and execution-priority system used by
 * independently executing application kernels.  It is owned by individual
 * application-kernel execution contexts and mediated by KDB (see ow_kdb.h).
 *
 * The separation from the host-kernel IRQL (ow_irql.h) is architectural, not
 * cosmetic:
 *
 *   - IRQL is the host kernel's native interrupt/execution-priority context.
 *   - KIRQL is the application kernel's virtual interrupt/execution-priority
 *     context.
 *
 * A KIRQL value is never an IRQL value and a KIRQL change never modifies host
 * IRQL state, the host interrupt mask, or the host interrupt controller.  The
 * KIRQL layer only manipulates the virtual per-context priority state and the
 * blocking policy derived from it.
 *
 * Domain: KIRQL_MINIMUM..KIRQL_MAXIMUM inclusive.  Blocking (sleep, blocking
 * wait, blocking mutex, blocking I/O, pageable-memory access) is prohibited
 * while a context is at or above KIRQL_NO_BLOCK (6).
 */
#ifndef OW_KIRQL_H
#define OW_KIRQL_H

#include "ow_types.h"
#include <stdint.h>
#include <stdbool.h>

/* Per-level stable names for every integer in the domain (generated). */
#include "ow_kirql_levels.h"

/* Kernel Interrupt Request Level: 8-bit virtual priority of one
 * application-kernel execution context.  Representable domain:
 * KIRQL_MINIMUM..KIRQL_MAXIMUM inclusive. */
typedef int8_t KIRQL;

/* Application-kernel KIRQL domain. */
#define KIRQL_MINIMUM      (-4)
#define KIRQL_MAXIMUM      16
#define KIRQL_NO_BLOCK      6

/* Number of representable KIRQL levels (inclusive of both endpoints). */
#define KIRQL_LEVEL_COUNT  (KIRQL_MAXIMUM - KIRQL_MINIMUM + 1)

/* Maximum number of outstanding (nested) KIRQL raises in one context. */
#define KIRQL_MAX_NESTING   8u

/* Reserved context identifier for the host-kernel execution context.  KIRQL
 * state is owned by application-kernel contexts; the host context uses this
 * reserved slot and is never owned by an application kernel. */
#define OW_KIRQL_CONTEXT_HOST  0u

/* Per-context nesting frame, mirroring the IRQL frame layout but in the KIRQL
 * domain.  Sequence token ownership is what makes nested and stale restoration
 * detectable. */
typedef struct _KIRQL_STATE {
    KIRQL      Level;      /* level the context restores to               */
    uint32_t   ContextId;  /* owning application-kernel context          */
    uint32_t   Sequence;   /* nesting token issued by the raise          */
    uint32_t   RefCount;   /* outstanding raises in the chain            */
} KIRQL_STATE;

/* ---- Queries -------------------------------------------------------------- */

/* The effective KIRQL of the currently executing application-kernel context. */
KIRQL KeGetCurrentKIrql(void);

/* The highest KIRQL level reached in the current context's raise chain. */
KIRQL KeGetHighestKIrql(void);

/* The base level of the current context's raise chain.  Equals the current
 * level while no nested raise is outstanding. */
KIRQL KeGetLowestKIrql(void);

/* True when Level lies inside the KIRQL domain. */
bool         KeIsKIrqlValid(KIRQL Level);

/* True when the current context may block (sleep / wait / mutex / I/O /
 * pageable access).  Blocking is prohibited at KIRQL >= KIRQL_NO_BLOCK. */
bool         KeCanBlockAtCurrentKIrql(void);

/* ---- Raise / lower -------------------------------------------------------- */

/* Raise the current application-kernel context to NewLevel, preserving the
 * previous level in *OldState.  Never touches host IRQL or the host interrupt
 * mask.  Returns OW_SUCCESS or the matching OW_ERR_*.
 *
 * The transition is validated: raising to a lower level is refused, an
 * out-of-range level is refused, an unknown context is refused, and a null
 * OldState is refused. */
OW_STATUS KeRaiseKIrql(KIRQL NewLevel, KIRQL_STATE *OldState);

/* Lower the current application-kernel context back to the level recorded in
 * *OldState, provided that *OldState is the outstanding raise frame of this
 * context.  Never touches host IRQL.  Refused when the frame is stale, when the
 * context does not own it, or when the restoration is out of order. */
OW_STATUS KeLowerKIrql(KIRQL_STATE *OldState);

/* ---- Subsystem lifecycle -------------------------------------------------- */

/* Initialise / release the application-KIRQL context table.  Idempotent; every
 * raise/lower refuses use before initialisation. */
OW_STATUS   OwKirqlInitialize(void);
void        OwKirqlShutdown(void);

/* Scheduler attribution: select the execution context whose KIRQL the calls
 * operate on.  Unbound threads use OW_KIRQL_CONTEXT_HOST; a KDB-bound thread
 * uses the instance id of the application kernel that owns it. */
void        OwKirqlSetCurrentContext(uint32_t ContextId);
uint32_t    OwKirqlGetCurrentContext(void);

/* ---- Context resolution --------------------------------------------------- */

/* The KIRQL execution context that governs the currently executing thread.
 * Unbound (host) threads resolve to OW_KIRQL_CONTEXT_HOST.  The context id is
 * written through OutContextId when it is non-null; this accessor therefore
 * returns the effective level of that context. */
void       KeGetCurrentKIrqlContextId(uint32_t* OutContextId);

/* True when ContextId identifies an application-kernel execution context
 * (as opposed to the reserved host context). */
bool         OwKdbContextIsApp(uint32_t ContextId);

#endif /* OW_KIRQL_H */
