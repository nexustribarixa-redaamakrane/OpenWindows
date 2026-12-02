/* irql/ow_irql.c - OpenWindows native Interrupt Request Level (IRQL) engine
 *
 * Logical, per-CPU interrupt/execution-priority system owned by the host
 * kernel.
 *
 *   - state is kept per CPU execution context (bounded table, no dynamic
 *     allocation);
 *   - raises push a nesting frame carrying a monotonic sequence token; lowers
 *     restore through the outstanding frame only, so nesting, out-of-order and
 *     stale restoration are all refused rather than silently repaired;
 *   - the hardware mask is only touched through the architecture backend, so the
 *     generic layer carries no interrupt-controller instructions;
 *   - blocking is decided by level (IRQL_NO_BLOCK) and never terminates context.
 *
 * This translation unit holds no architecture-specific behaviour beyond
 * delegating to the backend selected in inc/ow_arch.h.
 */
#include "ow_irql_internal.h"
#include "../inc/ow_kprintf.h"
#include "../inc/ow_diag.h"

#define OW_IRQL_IMPL_MAX_CPUS 8u

/* Per-CPU execution context: current level, base level and nesting chain. */
static OW_IRQL_CONTEXT g_Contexts[OW_IRQL_IMPL_MAX_CPUS];
static uint32_t g_CurrentContextId = 0u;
static bool g_Initialized = false;
static uint32_t g_NextSequence = 1u;

OW_STATUS OwIrqlInitialize(void) {
    const OW_IRQ_ARCH_BACKEND* backend;
    uint32_t i;

    if (g_Initialized) {
        return OW_SUCCESS;
    }

    backend = OwIrqlBackend();
    if (backend == (const OW_IRQ_ARCH_BACKEND*)0) {
        return OW_ERR_IRQL_NOT_INITIALIZED;
    }
    if (!backend->Supported) {
        return OW_ERR_IRQL_UNSUPPORTED_ARCH;
    }

    for (i = 0u; i < OW_IRQL_IMPL_MAX_CPUS; ++i) {
        g_Contexts[i].Base = IRQL_MINIMUM;
        g_Contexts[i].Level = IRQL_MINIMUM;
        g_Contexts[i].Depth = 0u;
    }

    g_CurrentContextId = 0u;
    g_Initialized = true;
    return OW_SUCCESS;
}

void OwIrqlShutdown(void) {
    uint32_t i;

    if (!g_Initialized) {
        return;
    }
    for (i = 0u; i < OW_IRQL_IMPL_MAX_CPUS; ++i) {
        g_Contexts[i].Base = IRQL_MINIMUM;
        g_Contexts[i].Level = IRQL_MINIMUM;
        g_Contexts[i].Depth = 0u;
    }
    g_CurrentContextId = 0u;
    g_Initialized = false;
}

IRQL KeGetCurrentIrql(void) {
    if (!g_Initialized) {
        return IRQL_MINIMUM;
    }
    if (g_CurrentContextId >= OW_IRQL_IMPL_MAX_CPUS) {
        return IRQL_MINIMUM;
    }
    if (g_Contexts[g_CurrentContextId].Depth == 0u) {
        return g_Contexts[g_CurrentContextId].Base;
    }
    return g_Contexts[g_CurrentContextId].Stack[g_Contexts[g_CurrentContextId].Depth - 1u];
}

IRQL KeGetHighestIrql(void) {
    uint32_t i;
    IRQL highest;

    if (!g_Initialized) {
        return IRQL_MINIMUM;
    }
    if (g_CurrentContextId >= OW_IRQL_IMPL_MAX_CPUS) {
        return IRQL_MINIMUM;
    }

    highest = g_Contexts[g_CurrentContextId].Base;
    for (i = 0u; i < g_Contexts[g_CurrentContextId].Depth; ++i) {
        if (g_Contexts[g_CurrentContextId].Stack[i] > highest) {
            highest = g_Contexts[g_CurrentContextId].Stack[i];
        }
    }
    return highest;
}

IRQL KeGetLowestIrql(void) {
    if (!g_Initialized) {
        return IRQL_MINIMUM;
    }
    if (g_CurrentContextId >= OW_IRQL_IMPL_MAX_CPUS) {
        return IRQL_MINIMUM;
    }
    return g_Contexts[g_CurrentContextId].Base;
}

bool KeIsIrqlValid(IRQL Level) {
    return (Level >= IRQL_MINIMUM) && (Level <= IRQL_MAXIMUM);
}

bool KeCanBlockAtCurrentIrql(void) {
    return (KeGetCurrentIrql() < IRQL_NO_BLOCK);
}

OW_STATUS KeRaiseIrql(IRQL NewLevel, IRQL_STATE *OldState) {
    const OW_IRQ_ARCH_BACKEND* backend;
    uint32_t context;
    uint32_t depth;
    uint32_t sequence;

    if (!g_Initialized) {
        return OW_ERR_IRQL_NOT_INITIALIZED;
    }
    if (!KeIsIrqlValid(NewLevel)) {
        return OW_ERR_IRQL_INVALID_LEVEL;
    }
    if (OldState == (IRQL_STATE*)0) {
        return OW_ERR_NULL_POINTER;
    }
    if (NewLevel < KeGetCurrentIrql()) {
        /* A raise never lowers: lowering goes through KeLowerIrql. */
        return OW_ERR_IRQL_INVALID_TRANSITION;
    }

    context = g_CurrentContextId;
    if (context >= OW_IRQL_IMPL_MAX_CPUS) {
        return OW_ERR_INVALID_PARAM;
    }
    if (g_Contexts[context].Depth >= IRQL_MAX_NESTING) {
        return OW_ERR_IRQL_INVALID_TRANSITION;
    }

    backend = OwIrqlBackend();
    if ((backend == (const OW_IRQ_ARCH_BACKEND*)0) || !backend->Supported ||
        !backend->SetIrql) {
        return OW_ERR_IRQL_UNSUPPORTED_ARCH;
    }
    if (!backend->SetIrql((uint64_t)NewLevel)) {
        return OW_ERR_IRQL_UNSUPPORTED_ARCH;
    }

    depth = g_Contexts[context].Depth;
    sequence = g_NextSequence;
    g_NextSequence++;

    OW_ASSERT_PRIORITY(depth < IRQL_MAX_NESTING, "irql raise depth");

    OldState->Level = g_Contexts[context].Level;
    OldState->ContextId = context;
    OldState->Sequence = sequence;
    OldState->RefCount = depth + 1u;

    if (depth == 0u) {
        /* First outstanding raise of this context: remember the base level. */
        g_Contexts[context].Base = g_Contexts[context].Level;
    }
    g_Contexts[context].Stack[depth] = NewLevel;
    g_Contexts[context].Sequences[depth] = sequence;
    g_Contexts[context].Depth = depth + 1u;
    g_Contexts[context].Level = NewLevel;

    return OW_SUCCESS;
}

OW_STATUS KeLowerIrql(IRQL_STATE *OldState) {
    if (!g_Initialized) {
        return OW_ERR_IRQL_NOT_INITIALIZED;
    }
    if (OldState == (IRQL_STATE*)0) {
        return OW_ERR_NULL_POINTER;
    }
    return OwIrqlContextRestore(g_CurrentContextId, OldState);
}

OW_STATUS OwIrqlContextRestore(uint32_t ContextId, const IRQL_STATE *InState) {
    const OW_IRQ_ARCH_BACKEND* backend;
    uint32_t top;

    if (!g_Initialized) {
        return OW_ERR_IRQL_NOT_INITIALIZED;
    }
    if (InState == (const IRQL_STATE*)0) {
        return OW_ERR_NULL_POINTER;
    }
    if (InState->ContextId != ContextId) {
        /* Restoration state belongs to the context that issued the raise. */
        return OW_ERR_IRQL_OWNERSHIP_VIOLATION;
    }
    if (!KeIsIrqlValid(InState->Level)) {
        return OW_ERR_IRQL_INVALID_RESTORE;
    }
    if (ContextId >= OW_IRQL_IMPL_MAX_CPUS) {
        return OW_ERR_INVALID_PARAM;
    }
    if (g_Contexts[ContextId].Depth == 0u) {
        /* Nothing was ever raised in this context. */
        return OW_ERR_IRQL_INVALID_RESTORE;
    }

    top = g_Contexts[ContextId].Depth - 1u;
    /* The saved level is the level to restore *to*, not the new level the raise
     * installed at the top of the stack.  Token identity is what proves this
     * frame is the outstanding one; a saved level above the raised level would
     * be a restoration that raises rather than lowers. */
    if (g_Contexts[ContextId].Sequences[top] != InState->Sequence) {
        return OW_ERR_IRQL_ORDER_VIOLATION;
    }
    if (InState->Level > g_Contexts[ContextId].Stack[top]) {
        return OW_ERR_IRQL_INVALID_RESTORE;
    }

    backend = OwIrqlBackend();
    if ((backend == (const OW_IRQ_ARCH_BACKEND*)0) || !backend->Supported ||
        !backend->SetIrql) {
        return OW_ERR_IRQL_UNSUPPORTED_ARCH;
    }
    if (!backend->SetIrql((uint64_t)InState->Level)) {
        return OW_ERR_IRQL_UNSUPPORTED_ARCH;
    }

    g_Contexts[ContextId].Depth = top;
    g_Contexts[ContextId].Level = InState->Level;
    OW_ASSERT_PRIORITY(g_Contexts[ContextId].Depth <= IRQL_MAX_NESTING,
                       "irql restore depth");
    return OW_SUCCESS;
}

OW_STATUS OwIrqlContextSave(uint32_t ContextId, IRQL_STATE *OutState) {
    if (!g_Initialized) {
        return OW_ERR_IRQL_NOT_INITIALIZED;
    }
    if (ContextId >= OW_IRQL_IMPL_MAX_CPUS) {
        return OW_ERR_INVALID_PARAM;
    }
    if (OutState == (IRQL_STATE*)0) {
        return OW_ERR_NULL_POINTER;
    }
    OutState->Level = g_Contexts[ContextId].Level;
    OutState->ContextId = ContextId;
    OutState->Sequence = (g_Contexts[ContextId].Depth > 0u)
                             ? g_Contexts[ContextId].Sequences[g_Contexts[ContextId].Depth - 1u]
                             : 0u;
    OutState->RefCount = g_Contexts[ContextId].Depth;
    return OW_SUCCESS;
}

uint32_t OwIrqlGetCurrentContextId(void) {
    return g_CurrentContextId;
}

void OwIrqlSetCurrentContextId(uint32_t ContextId) {
    if (ContextId >= OW_IRQL_IMPL_MAX_CPUS) {
        ContextId = 0u;
    }
    g_CurrentContextId = ContextId;
}

bool OwIrqlContextCanBlock(uint32_t ContextId, IRQL Level) {
    (void)ContextId;
    return (Level < IRQL_NO_BLOCK);
}
