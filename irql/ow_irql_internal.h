/* ow_irql_internal.h - private interfaces shared by the OpenWindows IRQL
 * implementation (irql/ow_irql.c) and its consumers.
 *
 * Nothing here is part of the public IRQL API (inc/ow_irql.h).  It exists so the
 * generic priority logic can stay free of architecture details while still being
 * reusable from the architecture backend, the scheduler and context migration.
 */
#ifndef OW_IRQL_INTERNAL_H
#define OW_IRQL_INTERNAL_H

#include "../inc/ow_irql.h"
#include "../inc/ow_arch.h"

/* Per-CPU execution context: the current level plus the nesting chain. */
typedef struct _OW_IRQL_CONTEXT {
    IRQL        Base;      /* level the context returns to when the outermost
                           * raise is matched (the raise-chain base)        */
    IRQL        Level;     /* current level (Base while nothing is raised)   */
    uint32_t    Depth;     /* number of outstanding raises                   */
    IRQL        Stack[8];  /* nested raise levels, innermost last            */
    uint32_t    Sequences[8]; /* matching nesting tokens                */
} OW_IRQL_CONTEXT;

/* Internal accessor used by the architecture backend and the memory/sleep
 * policy layers to ask whether one context may block at one level. */
bool OwIrqlContextCanBlock(uint32_t ContextId, IRQL Level);

/* Internal accessor: the context currently executing on this CPU. */
uint32_t OwIrqlGetCurrentContextId(void);
void     OwIrqlSetCurrentContextId(uint32_t ContextId);

/* Snapshot / restore of one context's nesting state (scheduler migration,
 * context hand-off).  Both are refused with OW_ERR_IRQL_* when the owning
 * context does not match or the subsystem is not initialised. */
OW_STATUS OwIrqlContextSave(uint32_t ContextId, IRQL_STATE *OutState);
OW_STATUS OwIrqlContextRestore(uint32_t ContextId, const IRQL_STATE *InState);

#endif /* OW_IRQL_INTERNAL_H */
