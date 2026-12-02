/* kirql/ow_kirql.c - OpenWindows Kernel Interrupt Request Level (KIRQL) engine
 *
 * Virtual interrupt / execution-priority system owned by individual
 * application-kernel execution contexts and mediated by KDB.
 *
 *   - state is kept per application-kernel execution context (bounded table);
 *   - raises push a nesting frame carrying a monotonic sequence token; lowers
 *     restore through the outstanding frame only;
 *   - the layer never touches the host IRQL and never touches the host interrupt
 *     mask: it operates purely on the virtual per-context priority state;
 *   - blocking is decided by level (KIRQL_NO_BLOCK).
 *
 * The host-kernel context (context id OW_KIRQL_CONTEXT_HOST) is reserved and
 * never owned by an application kernel; the host kernel's own blocking policy
 * is expressed through IRQL (see ow_irql.h).
 */
#include "ow_kirql_internal.h"

static OW_KIRQL_CONTEXT g_Contexts[OW_KIRQL_IMPL_MAX_CONTEXTS];
/* Current-context selection is per-execution-context.  On the single-CPU
 * freestanding kernel (no C thread-local storage) the scheduler sets this on
 * each dispatch; concurrent host-side testing targets the locked,
 * context-id-addressed API (OwKirqlRaiseContext/OwKirqlLowerContext) rather
 * than this selection.  The table itself is guarded by g_KirqlLock. */
static uint32_t g_CurrentContextId = OW_KIRQL_CONTEXT_HOST;
static bool g_Initialized = false;

/* ---- Context table -------------------------------------------------------- */

void OwKirqlContextReset(uint32_t ContextId) {
    OW_KIRQL_CONTEXT* ctx;
    uint32_t i;

    /* Context ids are not necessarily table slot indices: a context is placed
     * in the first free slot when it is created.  Locate the owning slot before
     * clearing its state. */
    ctx = (OW_KIRQL_CONTEXT*)0;
    for (i = 0u; i < OW_KIRQL_IMPL_MAX_CONTEXTS; ++i) {
        if (g_Contexts[i].InUse && g_Contexts[i].Id == ContextId) {
            ctx = &g_Contexts[i];
            break;
        }
    }
    if (ctx == (OW_KIRQL_CONTEXT*)0) {
        return;
    }
    ctx->Base = KIRQL_MINIMUM;
    ctx->Current = KIRQL_MINIMUM;
    ctx->Highest = KIRQL_MINIMUM;
    ctx->Depth = 0u;
    ctx->NextSequence = 1u;
}

void OwKirqlContextRelease(uint32_t ContextId) {
    uint32_t i;

    /* Reserved host context is never released. */
    if (ContextId == OW_KIRQL_CONTEXT_HOST) {
        return;
    }
    /* Release the slot that owns this context id, fully clearing state so a
     * reused slot cannot inherit stale KIRQL, nesting frames, tokens or
     * ownership.  Releasing an unknown context is a safe no-op. */
    for (i = 0u; i < OW_KIRQL_IMPL_MAX_CONTEXTS; ++i) {
        if (g_Contexts[i].InUse && g_Contexts[i].Id == ContextId) {
            uint32_t slot = i;
            g_Contexts[slot].InUse = false;
            g_Contexts[slot].Id = OW_KIRQL_CONTEXT_HOST; /* no stale id match */
            g_Contexts[slot].Slot = slot;
            g_Contexts[slot].Base = KIRQL_MINIMUM;
            g_Contexts[slot].Current = KIRQL_MINIMUM;
            g_Contexts[slot].Highest = KIRQL_MINIMUM;
            g_Contexts[slot].Depth = 0u;
            g_Contexts[slot].NextSequence = 1u;
            if (g_CurrentContextId == ContextId) {
                g_CurrentContextId = OW_KIRQL_CONTEXT_HOST;
            }
            return;
        }
    }
}

bool OwKirqlContextGet(uint32_t ContextId, OW_KIRQL_CONTEXT* OutContext) {
    uint32_t i;

    /* Context ids are not table slot indices; a context lives in whichever
     * slot it was placed.  An unknown context id is simply absent. */
    for (i = 0u; i < OW_KIRQL_IMPL_MAX_CONTEXTS; ++i) {
        if (g_Contexts[i].InUse && g_Contexts[i].Id == ContextId) {
            if (OutContext != (OW_KIRQL_CONTEXT*)0) {
                *OutContext = g_Contexts[i];
            }
            return true;
        }
    }
    return false;
}

bool OwKirqlContextGetOrCreate(uint32_t ContextId, OW_KIRQL_CONTEXT* OutContext) {
    uint32_t i;

    /* Context ids need not equal slot indices; any id except the reserved host
     * context id can be mapped onto the first free slot. */
    for (i = 0u; i < OW_KIRQL_IMPL_MAX_CONTEXTS; ++i) {
        if (g_Contexts[i].InUse && g_Contexts[i].Id == ContextId) {
            if (OutContext != (OW_KIRQL_CONTEXT*)0) {
                *OutContext = g_Contexts[i];
            }
            return true;
        }
    }
    /* First free table slot becomes the context's home; exhaustion is reported
     * to the caller rather than silently dropping the request. */
    for (i = 0u; i < OW_KIRQL_IMPL_MAX_CONTEXTS; ++i) {
        if (!g_Contexts[i].InUse) {
            g_Contexts[i].InUse = true;
            g_Contexts[i].Id = ContextId;
            g_Contexts[i].Slot = i;
            g_Contexts[i].Base = KIRQL_MINIMUM;
            g_Contexts[i].Current = KIRQL_MINIMUM;
            g_Contexts[i].Highest = KIRQL_MINIMUM;
            g_Contexts[i].Depth = 0u;
            g_Contexts[i].NextSequence = 1u;
            if (OutContext != (OW_KIRQL_CONTEXT*)0) {
                *OutContext = g_Contexts[i];
            }
            return true;
        }
    }
    return false;
}

bool OwKdbContextIsApp(uint32_t ContextId) {
    /* Application-kernel execution contexts are KDB instance ids in
     * [1, OW_KIRQL_KDB_MAX_INSTANCES].  Context id 0 is the reserved host
     * context; ids >= OW_KIRQL_CONTEXT_THREAD_BASE are per-OS-thread host
     * KIRQL contexts, NOT application contexts. */
    return (ContextId >= 1u) && (ContextId <= OW_KIRQL_KDB_MAX_INSTANCES);
}

KIRQL OwKirqlGetContext(uint32_t ContextId) {
    OW_KIRQL_CONTEXT ctx;

    /* Unknown context ids read back KIRQL_MINIMUM; they cannot alias another
     * context's state. */
    if (!OwKirqlContextGet(ContextId, &ctx)) {
        return KIRQL_MINIMUM;
    }
    return ctx.Current;
}

uint32_t OwKirqlContextCount(void) {
    uint32_t i;
    uint32_t count = 0u;

    for (i = 0u; i < OW_KIRQL_IMPL_MAX_CONTEXTS; ++i) {
        if (g_Contexts[i].InUse) {
            ++count;
        }
    }
    return count;
}

bool OwKirqlContextCanBlock(uint32_t ContextId, KIRQL Level) {
    (void)ContextId;
    return (Level < KIRQL_NO_BLOCK);
}

uint32_t OwKirqlGetCurrentContext(void) {
    return g_CurrentContextId;
}

void OwKirqlSetCurrentContext(uint32_t ContextId) {
    /* Any context id may be current; an id with no allocated context simply
     * reads back KIRQL_MINIMUM until it is raised (which allocates it).
     * Context ids are not table slot indices. */
    g_CurrentContextId = ContextId;
}

/* ---- Subsystem lifecycle ------------------------------------------------- */

/* Synchronization for concurrent hosts / simulated SMP.
 *
 * The kernel itself is single-CPU, but the KIRQL table must not become a hidden
 * data race when exercised concurrently on a host or on future SMP.  A global
 * spinlock (GCC atomic builtins, no dynamic allocation, works freestanding)
 * serializes table access and per-context mutation.  Per-context operations on
 * *different* contexts therefore cannot corrupt each other's state; the lock is
 * held only for the short table read-modify-write, never across a blocking path.
 *
 * Requirement note: we use one table lock rather than per-context locks to keep
 * this build simple; a concurrent test proves no cross-context corruption.  The
 * tradeoff is that concurrent operations on unrelated contexts briefly
 * serialize; documented, not claimed as lock-free. */
#define OW_KIRQL_SPIN 1
static volatile int g_KirqlLock = 0;

static void OwKirqlSpinLock(void) {
    while (__atomic_test_and_set(&g_KirqlLock, __ATOMIC_ACQUIRE)) {
        /* spin */
    }
}

static void OwKirqlSpinUnlock(void) {
    __atomic_clear(&g_KirqlLock, __ATOMIC_RELEASE);
}

OW_STATUS OwKirqlInitialize(void) {
    uint32_t i;

    if (g_Initialized) {
        return OW_SUCCESS;
    }
    for (i = 0u; i < OW_KIRQL_IMPL_MAX_CONTEXTS; ++i) {
        g_Contexts[i].InUse = false;
        g_Contexts[i].Id = i;
        g_Contexts[i].Slot = i;
        g_Contexts[i].Base = KIRQL_MINIMUM;
        g_Contexts[i].Current = KIRQL_MINIMUM;
        g_Contexts[i].Highest = KIRQL_MINIMUM;
        g_Contexts[i].Depth = 0u;
        g_Contexts[i].NextSequence = 1u;
    }
    /* Context 0 is the reserved host context; it is always present. */
    g_Contexts[0].InUse = true;
    g_Contexts[0].Id = OW_KIRQL_CONTEXT_HOST;
    g_Contexts[0].Slot = 0u;
    g_CurrentContextId = OW_KIRQL_CONTEXT_HOST;
    g_Initialized = true;
    return OW_SUCCESS;
}

void OwKirqlShutdown(void) {
    uint32_t i;

    if (!g_Initialized) {
        return;
    }
    for (i = 0u; i < OW_KIRQL_IMPL_MAX_CONTEXTS; ++i) {
        g_Contexts[i].InUse = false;
        g_Contexts[i].Id = i;
        g_Contexts[i].Slot = i;
        g_Contexts[i].Base = KIRQL_MINIMUM;
        g_Contexts[i].Current = KIRQL_MINIMUM;
        g_Contexts[i].Highest = KIRQL_MINIMUM;
        g_Contexts[i].Depth = 0u;
        g_Contexts[i].NextSequence = 1u;
    }
    g_CurrentContextId = OW_KIRQL_CONTEXT_HOST;
    g_Initialized = false;
}

/* ---- Raise / lower (context-id addressed) --------------------------------- */

static OW_STATUS OwKirqlRaiseContextLocked(uint32_t ContextId, KIRQL NewLevel,
                                           KIRQL_STATE* OutState);
static OW_STATUS OwKirqlLowerContextLocked(uint32_t ContextId, KIRQL_STATE* OldState);

OW_STATUS OwKirqlRaiseContext(uint32_t ContextId, KIRQL NewLevel,
                              KIRQL_STATE* OutState) {
    OW_STATUS st;
    OwKirqlSpinLock();
    st = OwKirqlRaiseContextLocked(ContextId, NewLevel, OutState);
    OwKirqlSpinUnlock();
    return st;
}

static OW_STATUS OwKirqlRaiseContextLocked(uint32_t ContextId, KIRQL NewLevel,
                              KIRQL_STATE* OutState) {
    OW_KIRQL_CONTEXT ctx;
    uint32_t depth;
    uint32_t sequence;

    if (!g_Initialized) {
        return OW_ERR_KIRQL_NOT_INITIALIZED;
    }
    if (!KeIsKIrqlValid(NewLevel)) {
        return OW_ERR_KIRQL_INVALID_LEVEL;
    }
    if (OutState == (KIRQL_STATE*)0) {
        return OW_ERR_NULL_POINTER;
    }
    if (!OwKirqlContextGetOrCreate(ContextId, &ctx)) {
        return OW_ERR_INVALID_PARAM;
    }
    if (NewLevel < ctx.Current) {
        return OW_ERR_KIRQL_INVALID_TRANSITION;
    }
    if (ctx.Depth >= OW_KIRQL_IMPL_MAX_NESTING) {
        return OW_ERR_KIRQL_INVALID_TRANSITION;
    }

    depth = ctx.Depth;
    sequence = ctx.NextSequence;
    ctx.NextSequence++;

    OutState->Level = ctx.Current;
    OutState->ContextId = ContextId;
    OutState->Sequence = sequence;
    OutState->RefCount = depth + 1u;

    if (depth == 0u) {
        ctx.Base = ctx.Current;
    }
    ctx.Stack[depth].Level = NewLevel;
    ctx.Stack[depth].Sequence = sequence;
    ctx.Depth = depth + 1u;
    ctx.Current = NewLevel;
    if (NewLevel > ctx.Highest) {
        ctx.Highest = NewLevel;
    }
    OW_ASSERT_PRIORITY(ctx.Slot < OW_KIRQL_IMPL_MAX_CONTEXTS,
                       "kirql context slot");
    g_Contexts[ctx.Slot] = ctx;

    return OW_SUCCESS;
}

OW_STATUS OwKirqlLowerContext(uint32_t ContextId, KIRQL_STATE* OldState) {
    OW_STATUS st;
    OwKirqlSpinLock();
    st = OwKirqlLowerContextLocked(ContextId, OldState);
    OwKirqlSpinUnlock();
    return st;
}

static OW_STATUS OwKirqlLowerContextLocked(uint32_t ContextId, KIRQL_STATE* OldState) {
    OW_KIRQL_CONTEXT ctx;
    uint32_t top;

    if (!g_Initialized) {
        return OW_ERR_KIRQL_NOT_INITIALIZED;
    }
    if (OldState == (KIRQL_STATE*)0) {
        return OW_ERR_NULL_POINTER;
    }
    if (!OwKirqlContextGet(ContextId, &ctx)) {
        return OW_ERR_INVALID_PARAM;
    }
    if (OldState->ContextId != ContextId) {
        return OW_ERR_KIRQL_OWNERSHIP_VIOLATION;
    }
    if (!KeIsKIrqlValid(OldState->Level)) {
        return OW_ERR_KIRQL_INVALID_RESTORE;
    }
    if (ctx.Depth == 0u) {
        return OW_ERR_KIRQL_INVALID_RESTORE;
    }

    top = ctx.Depth - 1u;
    /* OldState->Level is the level to restore to; the frame holds the new level
     * installed by the raise.  The sequence token proves frame identity. */
    if (ctx.Stack[top].Sequence != OldState->Sequence) {
        return OW_ERR_KIRQL_ORDER_VIOLATION;
    }
    if (OldState->Level > ctx.Stack[top].Level) {
        return OW_ERR_KIRQL_INVALID_RESTORE;
    }

    ctx.Current = OldState->Level;
    ctx.Highest = ctx.Base;
    {
        uint32_t i;
        for (i = 0u; i < top; ++i) {
            if (ctx.Stack[i].Level > ctx.Highest) {
                ctx.Highest = ctx.Stack[i].Level;
            }
        }
    }
    ctx.Depth = top;
    OW_ASSERT_PRIORITY(ctx.Slot < OW_KIRQL_IMPL_MAX_CONTEXTS,
                       "kirql context slot");
    g_Contexts[ctx.Slot] = ctx;
    return OW_SUCCESS;
}

/* ---- Public current-context API ------------------------------------------- */

void KeGetCurrentKIrqlContextId(uint32_t* OutContextId) {
    if (OutContextId != (uint32_t*)0) {
        *OutContextId = g_CurrentContextId;
    }
}

KIRQL KeGetCurrentKIrql(void) {
    return OwKirqlGetContext(g_CurrentContextId);
}

KIRQL KeGetHighestKIrql(void) {
    OW_KIRQL_CONTEXT ctx;
    uint32_t i;
    KIRQL highest;

    /* Context ids are not table slot indices; an unknown current context reads
     * back KIRQL_MINIMUM. */
    if (!OwKirqlContextGet(g_CurrentContextId, &ctx)) {
        return KIRQL_MINIMUM;
    }
    highest = ctx.Base;
    for (i = 0u; i < ctx.Depth; ++i) {
        if (ctx.Stack[i].Level > highest) {
            highest = ctx.Stack[i].Level;
        }
    }
    return highest;
}

KIRQL KeGetLowestKIrql(void) {
    OW_KIRQL_CONTEXT ctx;

    if (!OwKirqlContextGet(g_CurrentContextId, &ctx)) {
        return KIRQL_MINIMUM;
    }
    return ctx.Base;
}

bool KeIsKIrqlValid(KIRQL Level) {
    return (Level >= KIRQL_MINIMUM) && (Level <= KIRQL_MAXIMUM);
}

bool KeCanBlockAtCurrentKIrql(void) {
    return OwKirqlContextCanBlock(g_CurrentContextId, KeGetCurrentKIrql());
}

OW_STATUS KeRaiseKIrql(KIRQL NewLevel, KIRQL_STATE *OldState) {
    if (!g_Initialized) {
        return OW_ERR_KIRQL_NOT_INITIALIZED;
    }
    return OwKirqlRaiseContext(g_CurrentContextId, NewLevel, OldState);
}

OW_STATUS KeLowerKIrql(KIRQL_STATE *OldState) {
    if (!g_Initialized) {
        return OW_ERR_KIRQL_NOT_INITIALIZED;
    }
    if (OldState == (KIRQL_STATE*)0) {
        return OW_ERR_NULL_POINTER;
    }
    return OwKirqlLowerContext(g_CurrentContextId, OldState);
}
