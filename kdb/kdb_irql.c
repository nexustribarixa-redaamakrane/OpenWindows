/* kdb/kdb_irql.c - KDB mediation of application-kernel KIRQL.
 *
 * KDB is the mediation layer between application-kernel execution contexts and
 * the OpenWindows host kernel.  This module owns the KIRQL-facing half of that
 * mediation:
 *
 *   - validate application-kernel KIRQL requests (domain, transition, nesting);
 *   - maintain application-kernel priority state through the KIRQL engine;
 *   - enforce execution-context ownership (an application kernel may only
 *     manage the KIRQL of the context it owns);
 *   - prevent unauthorized host IRQL modifications from application contexts;
 *   - preserve KIRQL state during execution-context migration;
 *   - enforce blocking restrictions through the KIRQL blocking predicate.
 *
 * The KIRQL engine (kirql/ow_kirql.c) owns the per-context state; KDB only
 * mediates who may change it and hands validated transitions over.  Host IRQL
 * (irql/ow_irql.c) is never touched here, which is what keeps the two priority
 * domains independent.
 */
#include "kdb_internal.h"
#include "../kirql/ow_kirql_internal.h"
#include "../inc/ow_ps.h"

/* An application-kernel execution context may manage the KIRQL of the context
 * it owns; a host context (or a context it does not own) may not. */
static bool kdb_current_context_owns(uint32_t InstanceId) {
    OW_THREAD_OBJECT* thread;
    OW_KDB_BINDING binding;

    thread = OwPsGetCurrentThread();
    if (!thread) {
        return false;
    }
    if (!OwKdbExecPsGetBindingByThread(thread->Tid, thread->ProcessId, &binding)) {
        return false;
    }
    return (binding.InstanceId == InstanceId);
}

/* ---- KIRQL mediation ------------------------------------------------------ */

OW_STATUS OwKdbSetKIrql(uint32_t InstanceId, KIRQL NewLevel, KIRQL_STATE *OldState) {
    OW_STATUS st;

    if (!OwKdbIsReady()) {
        return OW_ERR_KIRQL_NOT_INITIALIZED;
    }
    if (InstanceId == OW_KDB_INVALID_ID || InstanceId > OW_KDB_MAX_INSTANCES) {
        return OW_ERR_KIRQL_OWNERSHIP_VIOLATION;
    }
    if (!kdb_current_context_owns(InstanceId)) {
        return OW_ERR_KIRQL_OWNERSHIP_VIOLATION;
    }

    st = OwKirqlRaiseContext(InstanceId, NewLevel, OldState);
    if (ow_status_error(st)) {
        return (OW_STATUS)st;
    }
    return OW_SUCCESS;
}

OW_STATUS OwKdbLowerKIrql(uint32_t InstanceId, KIRQL_STATE *OldState) {
    OW_STATUS st;

    if (!OwKdbIsReady()) {
        return OW_ERR_KIRQL_NOT_INITIALIZED;
    }
    if (InstanceId == OW_KDB_INVALID_ID || InstanceId > OW_KDB_MAX_INSTANCES) {
        return OW_ERR_KIRQL_OWNERSHIP_VIOLATION;
    }
    if (!kdb_current_context_owns(InstanceId)) {
        return OW_ERR_KIRQL_OWNERSHIP_VIOLATION;
    }

    st = OwKirqlLowerContext(InstanceId, OldState);
    if (ow_status_error(st)) {
        return (OW_STATUS)st;
    }
    return OW_SUCCESS;
}

KIRQL OwKdbGetKIrql(uint32_t InstanceId) {
    if (!OwKdbIsReady()) {
        return KIRQL_MINIMUM;
    }
    if (InstanceId == OW_KDB_INVALID_ID || InstanceId > OW_KDB_MAX_INSTANCES) {
        return KIRQL_MINIMUM;
    }
    return OwKirqlGetContext(InstanceId);
}

bool OwKdbCanBlockAtKIrql(uint32_t InstanceId, KIRQL Level) {
    (void)InstanceId;
    return OwKirqlContextCanBlock(InstanceId, Level);
}

bool OwKdbCanHostRaiseIrql(uint32_t InstanceId, IRQL NewLevel) {
    OW_THREAD_OBJECT* thread;
    OW_KDB_BINDING binding;

    (void)InstanceId;
    (void)NewLevel;
    thread = OwPsGetCurrentThread();
    if (!thread) {
        return false;
    }
    if (!OwKdbExecPsGetBindingByThread(thread->Tid, thread->ProcessId, &binding)) {
        /* Unbound thread: host context. */
        return true;
    }
    /* An application-kernel execution context is bound to some instance: it
     * must express priorities through KIRQL, never through host IRQL. */
    return false;
}

OW_STATUS OwKdbMigrateKIrqlState(uint32_t FromInstanceId, uint32_t ToInstanceId,
                                 KIRQL_STATE *OutState) {
    OW_KIRQL_CONTEXT from;
    KIRQL_STATE carried;
    KIRQL_STATE applied;
    OW_STATUS st;

    if (!OwKdbIsReady()) {
        return OW_ERR_KIRQL_NOT_INITIALIZED;
    }
    if (FromInstanceId == OW_KDB_INVALID_ID || FromInstanceId > OW_KDB_MAX_INSTANCES ||
        ToInstanceId == OW_KDB_INVALID_ID || ToInstanceId > OW_KDB_MAX_INSTANCES) {
        return OW_ERR_KIRQL_OWNERSHIP_VIOLATION;
    }
    if (!OwKirqlContextGet(FromInstanceId, &from)) {
        return OW_ERR_INVALID_PARAM;
    }

    carried.Level = from.Current;
    carried.ContextId = FromInstanceId;
    carried.Sequence = (from.Depth > 0u) ? from.Stack[from.Depth - 1u].Sequence : 0u;
    carried.RefCount = from.Depth;
    if (OutState == (KIRQL_STATE*)0) {
        return OW_ERR_NULL_POINTER;
    }
    *OutState = carried;

    /* Preserve the carried state: the source context gives up its chain and the
     * destination context adopts the carried level. */
    OwKirqlContextReset(FromInstanceId);
    st = OwKirqlRaiseContext(ToInstanceId, carried.Level, &applied);
    if (ow_status_error(st)) {
        return (OW_STATUS)st;
    }
    return OW_SUCCESS;
}
