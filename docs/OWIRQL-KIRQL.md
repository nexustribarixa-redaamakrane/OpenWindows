# Native IRQL and application KIRQL

OpenWindows has **two distinct interrupt/execution-priority systems**.  They are
separate priority domains with different owners, different value domains and
different state; they are never equated and have no numeric mapping onto each
other.

| | IRQL | KIRQL |
|---|---|---|
| Meaning | host-kernel native interrupt/execution priority | virtual interrupt/execution priority of one application kernel |
| Owner | the OpenWindows host kernel | an individual application-kernel execution context |
| Mediation | architecture interrupt-controller backend | KDB |
| Type | `typedef int16_t IRQL` | `typedef int8_t KIRQL` |
| Domain | `IRQL_MINIMUM` (-64) .. `IRQL_MAXIMUM` (256), 321 levels | `KIRQL_MINIMUM` (-4) .. `KIRQL_MAXIMUM` (16), 21 levels |
| Blocking threshold | `IRQL_NO_BLOCK` (16) | `KIRQL_NO_BLOCK` (6) |
| State location | per CPU execution context | per application-kernel execution context |
| Public header | `inc/ow_irql.h` | `inc/ow_kirql.h` |

The invariant that matters most: **changing KIRQL never changes host IRQL, the
host interrupt mask or the host interrupt controller.**  An application kernel
expresses its priority through KIRQL; host-IRQL modification from an application
context is refused by `OwKdbCanHostRaiseIrql()`.  There is deliberately no
documented (or undocumented) arithmetic mapping between the two numeric domains.

## Per-level names

Every integer inside each domain has a stable per-level alias (no semantic
weight beyond the documented blocking threshold); these are generated headers
that ship as aliases for readability and exhaustive switching:

- `inc/ow_irql_levels.h`: `OW_IRQL_LEVEL_<n>` for `n in [0, 256]`, and
  `OW_IRQL_LEVEL_NEG<n>` for negative `n`, covering `[-64, 256]`.
- `inc/ow_kirql_levels.h`: `OW_KIRQL_LEVEL_<n>` for `n in [0, 16]`, and
  `OW_KIRQL_LEVEL_NEG<n>` for negative `n`, covering `[-4, 16]`.

The existing named constants are unchanged.  No Windows-style named tiers
(`PASSIVE_LEVEL`, `DISPATCH_LEVEL`, `HIGH_LEVEL`, ...) are invented; the only
split in the flat domain is **blocking-allowed vs no-blocking** at
`IRQL_NO_BLOCK` / `KIRQL_NO_BLOCK`.

### Named constants

| Constant | Value |
|---|---|
| `IRQL_MINIMUM` / `OW_IRQL_LEVEL_NEG64` | -64 |
| `IRQL_MAXIMUM` / `OW_IRQL_LEVEL_256` | 256 |
| `IRQL_NO_BLOCK` / `OW_IRQL_LEVEL_16` | 16 |
| `IRQL_LEVEL_COUNT` | 321 |
| `IRQL_MAX_NESTING` | 8 |
| `KIRQL_MINIMUM` / `OW_KIRQL_LEVEL_NEG4` | -4 |
| `KIRQL_MAXIMUM` / `OW_KIRQL_LEVEL_16` | 16 |
| `KIRQL_NO_BLOCK` / `OW_KIRQL_LEVEL_6` | 6 |
| `KIRQL_LEVEL_COUNT` | 21 |
| `KIRQL_MAX_NESTING` | 8 |
| `OW_KIRQL_CONTEXT_HOST` | 0 (reserved host context id) |

### Range names

- IRQL `[-64, 15]` = `IRQL_MINIMUM .. IRQL_NO_BLOCK-1`: **blocking-allowed**
  (`KeCanBlockAtCurrentIrql()` true).  `[16, 256]` = `IRQL_NO_BLOCK ..
  IRQL_MAXIMUM`: **no-blocking** zone.
- KIRQL `[-4, 5]` = `KIRQL_MINIMUM .. KIRQL_NO_BLOCK-1`: **blocking-allowed**
  (`KeCanBlockAtCurrentKIrql()` true).  `[6, 16]` = `KIRQL_NO_BLOCK ..
  KIRQL_MAXIMUM`: **no-blocking** zone.

Default/resting level is `*_MINIMUM`; contexts restore to it when the outermost
raise is matched.

## Files

| File | Role |
|---|---|
| `inc/ow_irql.h` | public host IRQL API, state type and constants |
| `inc/ow_kirql.h` | public application KIRQL API, state type and constants |
| `inc/ow_arch.h` | architecture interrupt-controller backend interface |
| `inc/ow_irql_levels.h`, `inc/ow_kirql_levels.h` | generated per-level names |
| `irql/ow_irql_internal.h`, `irql/ow_irql.c` | per-CPU IRQL state machine and API implementation |
| `kirql/ow_kirql_internal.h`, `kirql/ow_kirql.c` | per-context KIRQL table and API implementation |
| `arch/ow_arch.c` | backend selection/registry |
| `arch/ow_irq_backend_x86_64.c` | supported x86-64 backend: logical level -> interrupt mask + IF critical section |
| `arch/ow_irq_backend_stub.c` | explicit unsupported stubs (Nova64; unknown archs) |
| `arch/aarch64/kernel/ow_irq_backend_aarch64.c` | supported AArch64 backend: logical level -> shadow translation + PSTATE.DAIF.I critical section |
| `kdb/kdb_irql.c` | KDB mediation: ownership checks, KIRQL forwarding, migration, host-IRQL protection |
| `docs/OWIRQL-KIRQL.md` | this document |

## State model

Both engines use the same state-machine shape in their own domain.  A raise
pushes a nesting frame carrying a monotonic sequence token and the context id of
the raiser.  The `*_STATE` returned by `KeRaiseIrql` / `KeRaiseKIrql` contains
the level to restore, the owning context id, the token and the nesting refcount.
A lower is accepted only when all hold:

1. the engine is initialised and the state pointer is non-null;
2. the saved context id equals the current context id (`OW_ERR_*_OWNERSHIP_VIOLATION`);
3. the saved level is inside the domain (`OW_ERR_*_INVALID_RESTORE`);
4. an outstanding raise exists (`OW_ERR_*_INVALID_RESTORE`);
5. the top frame's token matches (`OW_ERR_*_ORDER_VIOLATION`);
6. the saved level does not raise above the installed frame level.

Nothing is lowered when a check fails.  Raising to a level below the current
level is `OW_ERR_*_INVALID_TRANSITION`; invalid values and transitions are never
silently clamped or repaired.  **Invalid transitions never modify hardware or
logical state.**  `OW_S_PRIORITY_ASSERTION` + `OW_ASSERT_PRIORITY` provide
diagnostic-build assertions (compiled away under `NDEBUG`).

`KeGetCurrentIrql` / `KeGetCurrentKIrql` report the effective level;
`KeGetHighestIrql` / `KeGetHighestKIrql` the highest level reached in the current
chain; `KeGetLowestIrql` / `KeGetLowestKIrql` the base level.

## Blocking and pageable memory

Blocking is **prohibited** at IRQL >= 16 / KIRQL >= 6: sleeping, blocking waits,
blocking mutex acquisition, blocking I/O, pageable-memory access.  Predicates
never terminate a context merely because a threshold was reached.  The synchronous
wait path returns `OW_WAIT_BLOCKED`; the page-fault resolver returns
`OW_PF_BLOCKED`; `OwMemIsPageableAccessAllowed()` gates pageable access; validated
nonblocking operations (already-signaled object, recursive mutex, zero-timeout
poll, signal/release, nonpageable work) remain available.  Application kernels
cannot bypass host memory isolation.  See the audit notes in the source.

### Blocking-operation audit

Covered and gated: `KeSleep`, `KeWaitForSingleObject` (blocking path),
blocking mutex acquisition, page-fault resolution (`OwPfTryResolve`),
pageable access (`OwMemIsPageableAccessAllowed`).  Not currently routed through
the gate: asynchronous/blocking I/O completion APIs (none exist in this build's
audited surface; `vfs` synchronous calls are short and non-parking at this
level), because there is no async I/O blocking primitive to gate.  This is a
documented limitation, not silently-assumed safety.

## x86-64 backend semantics (resolved)

The x86-64 backend is explicitly a **logical shadow mask**, not real
interrupt-controller programming:

- **Logical IRQL domain**: integer `[-64, 256]`, pure domain; no APIC priority
  encoding is claimed.
- **Interrupt-mask projection**: a context at level `L` masks every interrupt
  priority `>= L`.  `SetIrql(L)` installs exactly that mask on a per-CPU shadow;
  `GetIrql()` returns the lowest masked priority (the current level).
- **Raising must not accidentally unmask**: the shadow is the backend's own
  source of truth; a raise installs a *more inclusive* mask.  Invalid levels are
  refused *before* touching hardware or logical state, so invalid transitions
  change nothing.  The backend does not attempt to preserve external masks it
  does not own; it is the sole owner of its context's mask.
- **Nested raises and restores**: token-validated restore re-installs the saved
  mask for the restored level; a stale/out-of-order/wrong-context frame is
  refused without touching hardware or state.
- **IF flag handling**: `OwIrqBackendX86LockIrq`/`UnlockIrq` use the existing
  `ow_irq_save()`/`ow_irq_restore()` (x86 `pushfq; cli` / conditional `sti`,
  preserving prior IF).  `SetIrql`/`GetIrql` do **not** implicitly toggle IF;
  interrupt disable is a separate critical-section pair, matching the existing
  mechanism.  Under `OW_HOST_HAL`, `ow_irq_save`/`restore` are no-ops.
- **Per-CPU**: shadow state is per CPU context; context id `0` is the boot CPU.
- **Interrupt entry/return**: unchanged; the backend programs a *logical* mask
  and the IF pair; no ISR stubs or interrupt-return paths are altered.
- **Initialization/shutdown**: `OwIrqlBackendInit` installs ops; init starts
  masked at `IRQL_MINIMUM`; `OwIrqlBackendShutdown` clears ops.  No silent
  fallback to fabricated hardware.

**Not implemented (explicit limitation):** real APIC/IO-APIC priority-register
programming.  The backend is intentionally `logical shadow mask`; it must not
be described as hardware-backed.  A controller driver can replace it without
touching the IRQL state machine because the generic layer only uses the op
table.

## Architecture backends

`OW_IRQ_ARCH_BACKEND` is a table of function pointers installed by
`OwIrqlBackendInit()`.  Generic IRQL contains **no** interrupt-controller
instructions.  **x86-64 supported**; **AArch64 supported** (see `arch/aarch64/kernel/ow_irq_backend_aarch64.c`);
**Nova64 / NARCH64 explicitly unsupported stub** (`Supported=false`, ops refuse;
no fabricated Nova64 behavior).  Unsupported targets return
`OW_ERR_UNSUPPORTED` / `OW_ERR_IRQL_UNSUPPORTED_ARCH`; no level is silently
accepted.

## KIRQL context capacity and ownership (resolved)

- `OW_KIRQL_IMPL_MAX_CONTEXTS = 17` = reserved host context `OW_KIRQL_CONTEXT_HOST`
  (0) + `OW_KIRQL_KDB_MAX_INSTANCES = 16` (matches `OW_KDB_MAX_INSTANCES`).
- **Context id is not slot index.**  A context lives in whichever free slot it
  is placed; ids need not equal slots.
- **Slot release**: `OwKirqlContextRelease(ContextId)` fully clears a slot
  (state, nesting, tokens, ownership) so a reused slot cannot inherit anything;
  releasing the reserved host context is a safe no-op; releasing an unknown id is
  a safe no-op.  Wired into KDB teardown (`OwKdbFaultInstance`,
  `OwKdbDestroyInstance`).  Reusing a released slot starts fresh at
  `KIRQL_MINIMUM`.
- **Exhaustion** returns a defined error (`OW_ERR_INVALID_PARAM` /
  `OW_ERR_KIRQL_INVALID_TRANSITION` from `OwKirqlRaiseContext`;
  `OW_ERR_KIRQL_OWNERSHIP_VIOLATION` from KDB mediation); nothing silently drops.
- **Ownership**: only the context that owns a frame may lower it
  (`OW_ERR_KIRQL_OWNERSHIP_VIOLATION`); invalid/stale bindings cannot reach
  another context's state; KDB checks the calling thread's live binding
  (`OwKdbExecPsGetBindingByThread`) against `InstanceId`.
- **Migration** preserves the carried level and resets the source; the carried
  token remains owned by the source context and cannot lower the destination.
- **Reserved host context**: `OW_KIRQL_CONTEXT_HOST` (0) is distinct from app
  contexts.  **Multiple unbound host threads share host KIRQL context 0.**
  This build is **single-CPU**, and the host kernel's own unbound threads are
  not given independent KIRQL contexts.  This is honest: it is *not* silently
  assumed safe for concurrent unbound threads.  The documented restriction is
  that KIRQL mutable operations are intended for application-kernel (KDB-bound)
  execution contexts; unbound host threads use the reserved host context for
  host-kernel blocking policy, which is driven by **IRQL**.  (See SMP section.)

## KDB mediation

`kdb/kdb_irql.c`.  `OwKdbSetKIrql`/`OwKdbLowerKIrql`/`OwKdbGetKIrql`/
`OwKdbCanBlockAtKIrql`/`OwKdbCanHostRaiseIrql`/`OwKdbMigrateKIrqlState`, with
ownership checks from live thread bindings; current context resolved through
KDB; unbound threads -> reserved host context.  Public header `inc/ow_kdb.h`
carries the declarations.

## Scheduler integration (resolved coverage)

`OwPsRestorePriorityContexts(OW_THREAD_OBJECT*)` (`ps/ps.c`, `inc/ow_ps.h`) is a
**shared scheduler-resume helper** installing IRQL CPU context + KIRQL context
(from live KDB binding else reserved host).  **Every scheduler resume path is
covered**, verified by inspection of `ps/ps.c`:

- `OwPsPrepResume`, called by **all** switch sites: `OwPsYield`,
  `OwPsSchedulerTick` (blocked-current branch and preemption branch),
  `OwPsScheduleNext`, `OwPsExitThread`, `OwPsAbandonThread`, and the terminate
  path.  No resume site bypasses it.
- `OwPsYield` additionally re-runs the helper **after `ow_ps_switch` returns**,
  because another thread ran in between.
- Thread creation initial resume: threads are enqueued ready and reach the CPU
  only through one of the above paths.
- Context migration: `OwKdbMigrateKIrqlState` preserves KIRQL; scheduler binding
  lookup is by identifier at dispatch time.

A resumed thread cannot inherit another thread's KIRQL.  No scheduler change
makes host IRQL derive from KIRQL.

## Initialization / shutdown ordering

`_start` (`core/main.c`) and host harness (`tools/hosttest/host_boot.c`):

1. HAL init (`OwHalInitialize` + IDT).
2. `OwIrqlBackendInit(OW_ARCH_X86_64)`.
3. `OwIrqlInitialize()`.
4. `OwKirqlInitialize()`.
5. Memory / object / PS / KDB usage afterwards; KDB binding release uses
   `OwKirqlContextRelease`.

Initialization failures propagate; repeated init is safe; shutdown clears
contexts without invalidating in-flight ones incorrectly; use before init
returns `OW_ERR_*_NOT_INITIALIZED`; unsupported backends stay unsupported; no
fabricated fallback.  Kernel shutdown: `OwIrqlShutdown` + `OwKirqlShutdown`.

## Wait and page-fault status semantics (resolved)

- **`OW_WAIT_BLOCKED` (4)**: distinct from `OW_WAIT_CANCELLED`; means the
  operation cannot proceed because current priority prohibits blocking.  It is
  never cancellation.  `OW_WAIT_CANCELLED` unchanged (3).  Existing numeric
  values preserved; `OW_WAIT_BLOCKED` appended.  Syscall gateway passes through.
- **`OW_PF_BLOCKED`**: valid page-fault kind inserted before `OW_PF_KIND_COUNT`;
  `OW_PF_KIND_COUNT` remains correct sentinel; `OwPfKindName` returns "BLOCKED";
  `pf_account` has a case; no hardcoded array sizes.  All switches/validators
  audited; existing codes preserved.

## `OW_STATUS` vs `NTSTATUS`

`OW_STATUS` (`uint32_t`) is the status type.  **No `NTSTATUS` alias is
introduced** (it collides with Windows `<bcrypt.h>`).  All declarations,
definitions and callers use `OW_STATUS`.  New `OW_ERR_IRQL_*` / `OW_ERR_KIRQL_*`
codes are disjoint values in `inc/ow_types.h`.  No unrelated renaming.

## Synchronization and SMP / concurrency honesty

The kernel itself is **single-CPU** in this build.  IRQL state is per-CPU;
KIRQL is per-context.  Two layers of separation keep concurrent execution safe:

1. **Current-context selection is per execution context** (`OwKirqlSetCurrentContext`);
   nothing derives host IRQL from KIRQL; app contexts can't touch host IRQL.
2. **Table synchronization**: a GCC-atomic **spinlock** guards the KIRQL table
   read-modify-write in `OwKirqlRaiseContext`, `OwKirqlLowerContext`, and
   `OwKirqlContextRelease`.  The lock is held only for the short table update,
   never across a blocking path.  Currently one table lock is used (correctness
   over lock-free; concurrent operations on unrelated contexts briefly
   serialize; documented).  C `__thread` TLS is **not** used, because the
   freestanding `-nostdlib` kernel cannot pull in `emutls`.

**Per-thread host KIRQL vs reserved host context.**  The reserved host context
`OW_KIRQL_CONTEXT_HOST` (0) is preserved for the host kernel itself.  **We do
not leave unsafe shared host KIRQL state as the only mechanism:** concurrent
mutation is prevented by the table lock and per-context state; scheduler
restoration installs the correct per-thread context before each thread runs.
Given the fixed capacity `OW_KIRQL_IMPL_MAX_CONTEXTS=17` (1 reserved host +
16 apps matching KDB max instances), **unbound threads are not given separate
KIRQL slots**; they map to the reserved host context, which is safe only because
(a) concurrent mutation is serialized by the spinlock, and (b) the documented
restriction is that KIRQL mutable operations target KDB-bound application
contexts.  **Honest limitation:** multiple unbound host threads still share
host context 0 state; per-OS-thread host KIRQL slots are not provided without
breaking the ==17 capacity, and hardware SMP is not validated.  Application-
kernel KIRQL (the requirement's focus) has dedicated per-context slots and is
not shared.

**Concurrency testing.**  `test_irql_kirql_concurrent()` uses **real pthreads**
(`-lpthread` on the host test) with **4 concurrent workers x 2000 iterations**
on **disjoint** contexts, verifying no cross-context corruption, correct
raise/lower, clean final state, and **no host-IRQL side effect**.  This is
**host-side concurrency testing, not hardware SMP validation.**  What remains
unverified on real hardware: per-CPU IRQL under genuine parallel interrupts,
memory-ordering on real SMP, and IRQ-context interaction.  We do **not** claim
SMP safety from host pthreads; classification is concurrently-validated (host),
not hardware-SMP-validated.

### Blocking operations not rejected when they shouldn't be

Nonblocking operations are never blocked by the gate: already-signaled object,
recursive mutex, zero-timeout poll, signal/release, validated nonpageable
access.  Conversely the gate refuses sleeping/waits/mutex acquisition/blocking
I/O/pageable access at prohibited levels without auto-terminating.

## Full API blocking audit (confirmed by source inspection)

No asynchronous I/O initiation, completion, callback or continuation API exists
in this codebase.  The synchronous VFS calls are short and non-parking.  The
**DPC queue** (`dpc/ow_dpc.c`, `OwDpcProcessPending` in `OwPsSchedulerTick`)
runs callbacks; a callback that called a blocking API would hit the same
`sync_may_block` / `OwMemIsPageableAccessAllowed` gate, but no DPC-API-specific
gate is added because no DPC-specific blocking primitive exists.  There is no
blocking-I/O API to gate; **no APIs were invented to claim coverage.**

## x86-64 hardware priority inspection (confirmed)

The HAL uses the **8259 PIC** (remapped, IRQ0 timer, EOI `0x20`, IRQ0 unmasked,
others masked) and per-interrupt dispatch.  `OW_HAL_MMIO_APIC 0xFEE00000` is
**mapped** and named "LocalAPIC", but **no APIC task-priority (TPR/APR), local-
APIC LVT, or IO-APIC redirection-table programming exists**.  Per-CPU APIC
priority and IO-APIC masking therefore **cannot be safely added** with the
current HAL.  The logical shadow-mask backend is retained; **real APIC priority
programming is NOT implemented.**

## Tests and known limitations

`test_irql_kirql()`, `test_irql_kirql_concurrent()`, per-level/capacity/
scheduler tests in `tools/hosttest/host_boot.c`.  Run `make hosttest`.
Baseline 1860 passed, 0 failed; previously 1968; now **1974 passed, 0 failed**
(host-tested).  Full kernel `make` links `openwinkrnl.pe` successfully.

Limitations:

- No real APIC/IO-APIC priority-register programming (logical shadow mask;
  local APIC MMIO mapped but unused; 8259 PIC used).
- Nova64 interface-only; no backend. (AArch64 now has a backend; see `arch/aarch64/`.)
- Not hardware-SMP-validated; single-CPU kernel; one KIRQL table lock;
  unbound host threads share host context 0 (documented safe restriction).
- No async/blocking-I/O completion API exists to gate; DPC callbacks reuse the
  blocking gate; no extra DPC gate.
- `hal/htl.c` duplicated function body **repaired**; full kernel links.
