/* ow_kirql_internal.h - private interfaces shared by the OpenWindows KIRQL
 * implementation (kirql/ow_kirql.c) and its consumers (KDB mediation,
 * blocking policy, scheduler attribution).
 *
 * Nothing here is part of the public KIRQL API (inc/ow_kirql.h).
 */
#ifndef OW_KIRQL_INTERNAL_H
#define OW_KIRQL_INTERNAL_H

#include "../inc/ow_kirql.h"
#include "../inc/ow_diag.h"

/* Bounded context table.  Context ids are independent of storage slots.
 *
 * Capacity exceeds the previous fixed 17 and is composed of:
 *   - OW_KIRQL_RESERVED_HOST_COUNT (1) reserved host context id 0;
 *   - OW_KIRQL_KDB_MAX_INSTANCES (16) application contexts matching KDB;
 *   - OW_KIRQL_MAX_HOST_THREADS per-OS-thread host KIRQL contexts.
 *
 * The table is static and bounded; no dynamic allocation is used. */
#define OW_KIRQL_RESERVED_HOST_COUNT 1u
#define OW_KIRQL_KDB_MAX_INSTANCES   16u   /* matches OW_KDB_MAX_INSTANCES */
#define OW_KIRQL_MAX_HOST_THREADS    16u
#define OW_KIRQL_IMPL_MAX_CONTEXTS \
    (OW_KIRQL_RESERVED_HOST_COUNT + OW_KIRQL_KDB_MAX_INSTANCES + OW_KIRQL_MAX_HOST_THREADS)

/* First per-OS-thread host KIRQL context id.  Unbound threads receive a
 * dedicated host context here instead of sharing reserved host context 0. */
#define OW_KIRQL_CONTEXT_THREAD_BASE (OW_KIRQL_RESERVED_HOST_COUNT + OW_KIRQL_KDB_MAX_INSTANCES)

/* Maximum outstanding (nested) KIRQL raises per context. */
#define OW_KIRQL_IMPL_MAX_NESTING 8u

/* One outstanding KIRQL raise frame. */
typedef struct _OW_KIRQL_FRAME {
    KIRQL      Level;
    uint32_t   Sequence;
} OW_KIRQL_FRAME;

/* One application-kernel execution context: base level, current level, peak
 * and the nesting chain used for properly nested restoration. */
typedef struct _OW_KIRQL_CONTEXT {
    bool       InUse;
    uint32_t   Id;
    uint32_t   Slot;
    KIRQL      Base;
    KIRQL      Current;
    KIRQL      Highest;
    uint32_t   Depth;
    OW_KIRQL_FRAME Stack[OW_KIRQL_IMPL_MAX_NESTING];
    uint32_t   Sequences[OW_KIRQL_IMPL_MAX_NESTING];
    uint32_t   NextSequence;
} OW_KIRQL_CONTEXT;

/* Reset one context (host context included). */
void OwKirqlContextReset(uint32_t ContextId);

/* Look up a context by identifier.  Returns false when the context is unknown
 * or the id is out of range. */
bool OwKirqlContextGet(uint32_t ContextId, OW_KIRQL_CONTEXT* OutContext);

/* Release one application context, clearing its slot fully (state, nesting,
 * tokens, ownership) so a reused slot cannot inherit anything.  The reserved
 * host context is never released; releasing an unknown id is a safe no-op. */
void OwKirqlContextRelease(uint32_t ContextId);

/* Get an existing context or allocate the first free table slot for a new one.
 * Returns false when the table is exhausted. */
bool OwKirqlContextGetOrCreate(uint32_t ContextId, OW_KIRQL_CONTEXT* OutContext);

/* True when ContextId is an application-kernel execution context. */
bool OwKdbContextIsApp(uint32_t ContextId);

/* Raise the context ContextId to NewLevel, preserving the previous level in
 * *OutState.  Refused with the matching OW_ERR_KIRQL_* when the domain, the
 * transition, the nesting depth, the context table or OldState is invalid. */
OW_STATUS OwKirqlRaiseContext(uint32_t ContextId, KIRQL NewLevel,
                              KIRQL_STATE* OutState);

/* Lower context ContextId back to the level recorded in *OldState, provided
 * *OldState is that context's outstanding raise frame. */
OW_STATUS OwKirqlLowerContext(uint32_t ContextId, KIRQL_STATE* OldState);

/* Effective KIRQL of one context. */
KIRQL OwKirqlGetContext(uint32_t ContextId);

/* Number of contexts currently held in the bounded table. */
uint32_t OwKirqlContextCount(void);

/* Blocking policy for one context at one level. */
bool OwKirqlContextCanBlock(uint32_t ContextId, KIRQL Level);

/* Current KIRQL context of the executing CPU context. */
uint32_t OwKirqlGetCurrentContext(void);
void     OwKirqlSetCurrentContext(uint32_t ContextId);

/* Resolves the context id governing the currently executing thread and reports
 * the effective level of that context. */
void       KeGetCurrentKIrqlContextId(uint32_t* OutContextId);

/* ---- Subsystem lifecycle ------------------------------------------------- */
OW_STATUS OwKirqlInitialize(void);
void     OwKirqlShutdown(void);

#endif /* OW_KIRQL_INTERNAL_H */
