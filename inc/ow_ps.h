/* ow_ps.h - NT-like Process / Thread subsystem + Round-Robin Scheduler
 *
 * Non-POSIX, zero-allocation design: static tables sized at compile time.
 * All code runs in Ring 0 for now; Ring 3 user-mode separation is deferred.
 * The scheduler is a simple round-robin with configurable quantum (ticks).
 * Preemption is provided by the PIT IRQ0 tick (100 Hz); cooperative yield
 * is available via OwPsYield() and the OW_SYS_PS_YIELD system call.
 *
 * Processes are NT-inspired "executive objects" with a Name, ProcessId,
 * VadRoot (virtual address-space bookkeeping), exit status and a thread
 * list.  Threads are kernel-mode "executive threads" with their own
 * saved context (Rip/Rsp/callee-saved), kernel stack, entry function
 * and timeslice.
 *
 * C99 freestanding.  No dynamic heap allocation.  */
#ifndef OW_PS_H
#define OW_PS_H

#include "ow_types.h"
#include "ow_object.h"
#include "ow_memory.h"
/* For OW_CIS_VERDICT, returned by OwPsLastCisVerdict().  ow_cis.h includes only
 * ow_types.h and ow_sha256.h, so this is not a cycle -- cis_core.c includes this
 * header and ow_cis.h knows nothing about processes. */
#include "ow_cis.h"

/* ---- Compile-time limits ------------------------------------------------ */
#define OW_PS_MAX_PROCESSES     64U
#define OW_PS_MAX_THREADS       256U
#if defined(__aarch64__)
#define OW_PS_KERNEL_STACK      (128U * 1024U) /* 128 KiB per thread (AArch64 trap frames/deeper call chains) */
#else
#define OW_PS_KERNEL_STACK      (16U * 1024U)  /* 16 KiB per thread */
#endif
#define OW_PS_DEFAULT_QUANTUM   10U            /* 100 ms at 100 Hz tick */

#define OW_PS_PID_KERNEL        0U
#define OW_PS_PID_INIT          1U
#define OW_PS_TID_SYSTEM        0U

/* Security principals for the OWFS permission model.  UID 0 is the superuser
 * and bypasses every permission and hidden-file check
 * (OpenWindows-Storage/common/include/ow_sec.h).  Every process is created
 * unprivileged; OwPsLoadImage promotes a process according to its image's OWX
 * subsystem, which is the same byte the CIS measurement already records. */
#define OW_PS_UID_ROOT          0U
#define OW_PS_GID_ROOT          0U
#define OW_PS_UID_USER          1000U
#define OW_PS_GID_USER          1000U

/* ---- Process / thread states (NT-flavored, non-POSIX) ------------------- */
typedef enum _OW_PROCESS_STATE {
    OW_PS_PROC_CREATED = 0,
    OW_PS_PROC_RUNNING,
    OW_PS_PROC_TERMINATED
} OW_PROCESS_STATE;

typedef enum _OW_THREAD_STATE {
    OW_THR_DORMANT = 0,
    OW_THR_READY,
    OW_THR_RUNNING,
    OW_THR_BLOCKED,
    OW_THR_TERMINATED
} OW_THREAD_STATE;

/* ---- Thread register context ----------------------------------------------
 * Every thread's resume point is stored as a full ISR-style frame mirror
 * (identical layout to ow_hal_frame_t's interesting fields) plus an explicit
 * ResumeRsp so iretq can land anywhere (cold threads go straight to their
 * kernel stack).  All switching is funneled through this one structure.
 *
 *   +0x00 ResumeRsp          (desired RSP right after iretq restores us)
 *   +0x08 Frame[RAX..R15]    (15 GP registers, 8 bytes each: +0x08..+0x78)
 *   +0x80 vector             (always 0)
 *   +0x88 error_code         (always 0)
 *   +0x90 rip                (resume RIP)
 *   +0x98 cs                 (kernel code selector 0x08)
 *   +0xA0 rflags             (IF kept set so resumed threads stay preemptable)
 *   +0xA8 rsp (unused by ring0 resume), +0xB0 ss (unused)
 *   -> total 184 bytes                                                       */
#define OW_THREAD_FRAME_GPS   15U
typedef struct _OW_THREAD_CONTEXT {
    uint64_t ResumeRsp;                              /* +0x00 */
    uint64_t Gpr[OW_THREAD_FRAME_GPS];               /* +0x08 rax..r15 */
    uint64_t Vector;                                 /* +0x80 */
    uint64_t ErrorCode;                              /* +0x88 */
    uint64_t Rip;                                    /* +0x90 */
    uint64_t Cs;                                     /* +0x98 */
    uint64_t Rflags;                                 /* +0xA0 */
    uint64_t RspSlot;                                /* +0xA8 (unused) */
    uint64_t SsSlot;                                 /* +0xB0 (unused) */
#if defined(__aarch64__)
    uint64_t FpD8_D15[8];                            /* +0xB8 d8-d15 callee-saved */
    uint64_t Fpcr;                                   /* +0xF8 */
    uint64_t Fpsr;                                   /* +0x100 */
#endif
} OW_THREAD_CONTEXT;                                 /* x86:184 bytes, AArch64:264 bytes */

/* ---- Forward declarations ----------------------------------------------- */
#ifndef OW_PROCESS_TYPEDEF_DEFINED
#define OW_PROCESS_TYPEDEF_DEFINED
typedef struct _OW_PROCESS_OBJECT OW_PROCESS_OBJECT;
#endif
#ifndef OW_THREAD_TYPEDEF_DEFINED
#define OW_THREAD_TYPEDEF_DEFINED
typedef struct _OW_THREAD_OBJECT  OW_THREAD_OBJECT;
#endif
#ifndef OW_DISPATCHER_TYPEDEF_DEFINED
struct _OW_DISPATCHER_OBJECT;                /* defined in ow_sync.h */
#endif

/* ---- Thread Object (ETHREAD-like) --------------------------------------- */
struct _OW_THREAD_OBJECT {
    OW_OBJECT_HEADER    Header;
    uint32_t            Tid;
    uint32_t            ProcessId;
    OW_THREAD_STATE     State;
    OW_THREAD_CONTEXT   Context;
    uint64_t            StackBase;
    uint64_t            StackSize;
    uint64_t            EntryFunction;
    uint64_t            EntryArg;
    uint32_t            Quantum;
    OW_THREAD_OBJECT*   NextReady;

    /* Dispatcher-wait linkage (see ow_sync.h / sync/ow_sync.c). */
    struct _OW_DISPATCHER_OBJECT* WaitObject; /* object this thread blocks on */
    OW_THREAD_OBJECT*   NextWait;             /* next waiter in object's list */
    uint64_t            WaitTimeout;          /* absolute tick (0 = infinite) */
};

/* ---- Process Object (EPROCESS-like) ------------------------------------- */
struct _OW_PROCESS_OBJECT {
    OW_OBJECT_HEADER    Header;
    uint32_t            ProcessId;
    OW_PROCESS_STATE    State;
    uint32_t            ParentProcessId;
    uint64_t            ExitStatus;
    uint64_t            EntryPoint;      /* Loaded image entry (nonzero for valid owinit) */
    uint64_t            Pml4Phys;        /* Per-process CR3 root (VA==PA); 0 = use boot root */
    OW_VAD_NODE*        VadRoot;
    /* Private, exclusively owned physical frames for this process.  Demand
     * paging charges 4 KiB frames out of this run, which is what makes a
     * user page a real private page instead of an alias of the boot identity
     * map.  Unreserved (Base == 0) on host builds. */
    OW_FRAME_RUN        FrameRun;
    uint32_t            ThreadCount;
    uint32_t            PrimaryThreadId;
    char                Name[64];

    /* ---- Per-process user-space state (no global counterpart) -------------
     * These used to be kernel globals in the syscall dispatcher, which meant
     * two processes shared one VAD tree and one heap cursor.  They are per
     * process precisely so a CPL3 request can only ever reach the address
     * space of the process that made it. */
    uint64_t            UserBrk;        /* next free user heap byte       */
    uint64_t            UserStackTop;   /* top of this process's user stack */
    uint64_t            EntryReturn;    /* C-ABI return address for the image entry */

    /* ---- Security principal (OWFS permission model) ----------------------
     * OWFS makes its access decisions against a single global current identity
     * (ow_sec.h), which is superuser by default and which the kernel never
     * changed -- so every OWFS check was decided against root.  Pinning the
     * caller's identity on the process and loading it around each filesystem
     * call the dispatcher makes on that process's behalf is what makes an OWFS
     * permission decision a decision about the caller.  Uid 0 is the superuser.
     * Both default to 0 for the kernel's own boot context; ordinary processes
     * are seeded unprivileged at creation. */
    uint32_t            Uid;
    uint32_t            Gid;
};

/* ---- API ---------------------------------------------------------------- */

/* Boot-time init: clears tables, builds idle process/thread 0 (the current
 * boot context).  Does NOT start the timer IRQ; call OwPsStartScheduler()
 * after OwPsInitialize() + OwPsCaptureBootContext(). */
OW_STATUS    OwPsInitialize(void);
void          OwPsStartScheduler(void);

/* Called once from _start() after OwPsInitialize() to snapshot the current
 * CPU context into Thread 0 (the system/shell thread) so that if the
 * scheduler later switches away, it can switch back here. */
void          OwPsCaptureBootContext(void);

/* Process / Thread management */
OW_PROCESS_OBJECT* OwPsCreateProcess(const char* Name, uint32_t ParentPid);
OW_THREAD_OBJECT*  OwPsCreateThread(OW_PROCESS_OBJECT* Proc,
                                    uint64_t EntryFunction,
                                    uint64_t EntryArg);
OW_THREAD_OBJECT*  OwPsCreateUserThread(OW_PROCESS_OBJECT* Proc,
                                        uint64_t EntryAddress,
                                        uint64_t UserStackTop);

/* Variant that seeds a C-ABI landing frame.  ResumeRsp is the stack pointer the
 * thread holds once iretq retires; ow_ps_resume_thread builds the 5-word
 * [rip][cs][rflags][rsp][ss] operand itself at ResumeRsp-40, so nothing is
 * pre-written into user memory here.  ReturnAddress, when non-zero, must
 * already sit at [ResumeRsp] so a `ret` out of the image entry lands on a real
 * target: a loaded executable that returns from its entry point must land
 * somewhere defined, or the process jumps into garbage. */
OW_THREAD_OBJECT*  OwPsCreateUserThreadFrame(OW_PROCESS_OBJECT* Proc,
                                             uint64_t EntryAddress,
                                             uint64_t ResumeRsp,
                                             uint64_t ReturnAddress);

/* Maximum number of arguments the launcher will place on a user stack.  A fixed
 * bound (not derived from the page size) keeps the per-string VA table on the
 * kernel stack and turns an absurd argc into a clean refusal rather than an
 * arithmetic surprise. */
#define OW_ARGV_MAX 64

/* Bring a loaded image to CPL3: declares/maps this process's stack and guard
 * band, writes the initial return address, and enqueues the entry thread. */
OW_STATUS    OwPsLaunchUserImage(OW_PROCESS_OBJECT* Proc);

/* As OwPsLaunchUserImage(), but the entry thread is handed a documented
 * process-entry argc/argv: RCX = argc, RDX = &argv[0], R8 = 0 (no envp), with
 * the strings and the NULL-terminated argv[] array copied into this process's
 * own user stack page above the initial RSP.  `argv` entries must point at
 * kernel memory; the launcher copies them into the new address space, so no
 * user pointer supplied by a spawning process is ever dereferenced or trusted.
 *
 * The register choice is the Microsoft x64 ABI, not SysV: every .owx image is
 * built by the MinGW-w64 GCC target (x86_64-w64-mingw32) and its PE entry point
 * is the compiled C `main`, which reads argc from RCX and argv from RDX.  A
 * SysV image would read RDI/RSI instead and therefore is not supported by this
 * contract.
 *
 * `Publish` controls when the entry thread becomes schedulable.  true (the
 * default used by OwPsLaunchUserImage) enqueues it before returning, so any
 * CPL3 entry can happen as soon as a scheduling event picks it up.  false
 * leaves it DORMANT: the caller is expected to complete its own bookkeeping
 * (for KDB, installing the instance binding) and then call OwPsWakeThread().
 * That closes the window in which a PIT preemption could enter a payload whose
 * authority is not yet recorded. */
OW_STATUS    OwPsLaunchUserImageEx(OW_PROCESS_OBJECT* Proc, int argc,
                                   const char* const argv[], bool Publish);

/* Pure, host-testable stamp for the process-entry argument registers.  Sets the
 * Microsoft x64 slots in `Context` that ow_ps_resume_thread loads at CPL3:
 * Gpr[1] = RCX = argc, Gpr[2] = RDX = argv (the VA of argv[0] as returned by
 * OwPsBuildArgv), Gpr[5] = R8 = envp = 0.  OwPsLaunchUserImageEx calls exactly
 * this, so the host harness asserts the same code the launcher runs. */
void         OwPsStampEntryArgs(OW_THREAD_CONTEXT* Context, int argc,
                                uint64_t argv_va);

/* Pure, host-testable argv block builder.  Lays `argc` NUL-terminated strings
 * and a NULL-terminated argv[] pointer array into the top of a single user stack
 * page: `page` is exactly OW_PAGE_SIZE bytes and `page_top_va` is the user VA one
 * past page[OW_PAGE_SIZE-1].  Returns OW_SUCCESS and the VA of argv[0] in
 * *out_argv_va.  Rejects a NULL argument, argc outside 0..OW_ARGV_MAX, a
 * non-page-aligned page_top_va, and any block that does not fit in the page; it
 * never truncates. */
OW_STATUS    OwPsBuildArgv(uint8_t* page, uint64_t page_top_va, int argc,
                           const char* const argv[], uint64_t* out_argv_va);

void          OwPsExitThread(uint64_t ExitStatus);
void          OwPsTerminateProcess(OW_PROCESS_OBJECT* Proc, uint64_t ExitStatus);

/* OWX image loader: parses a raw OWX1 buffer and maps its sections into the
 * process's OWN address space inside the guarded user window.  Every page is
 * charged from the process's private frame run -- there is no shared exec
 * arena any more -- code lands executable and every data section lands
 * execute-disabled.  On success Proc->EntryPoint is a user-window virtual
 * address ready for OwPsLaunchUserImage. */
/* Maps a verified image.  Refuses unless OwCisVerifyImage returns TRUSTED.
 *
 * On refusal nothing is mapped, no VAD is published, and Proc->EntryPoint stays
 * 0: the CIS gate runs before the first frame charge, so there is no partial
 * state for the caller to unwind.  The returned OW_STATUS is distinct per CIS
 * verdict (OW_ERR_CIS_UNSIGNED, _BAD_SIGNATURE, _UNKNOWN_KEY, _KEY_REVOKED,
 * _DIGEST_MISMATCH, _MALFORMED, _POLICY, _ERROR); call OwPsLastCisVerdict() for
 * the untranslated enum.
 *
 * ImageSize is the caller's own count of bytes in hand, not a value read from
 * the image.  A caller that passes an attacker-influenced size here is handing
 * the loader a buffer it cannot vouch for.
 *
 * RecordFlags says WHY the load is happening -- OW_CIS_RECORD_BOOT for the
 * kernel's own hand-off, OW_CIS_RECORD_SPAWN for OW_SYS_PS_SPAWN_OWX -- and is
 * recorded verbatim in the measurement entry.  It is a parameter rather than
 * something derived from Proc because the loader cannot tell those two apart by
 * looking: both arrive as an ordinary process object, and a caller that
 * hardcoded the boot provenance would have the measurement log asserting that a
 * userspace spawn came from the kernel.  Nothing here consults it to decide
 * whether to verify; an unrecognised value is refused rather than ignored, so a
 * caller that grows a third path has to name it instead of silently falling
 * through as something else. */
OW_STATUS    OwPsLoadImage(OW_PROCESS_OBJECT* Proc,
                           const uint8_t* OwxBuffer,
                           uint32_t OwxSize,
                           uint32_t RecordFlags);

/* The CIS verdict from the most recent OwPsLoadImage call, untranslated.
 * OW_CIS_VERDICT_NONE before the first load.  Set on failure as well as on
 * success, so a refused load reports its own reason. */
OW_CIS_VERDICT OwPsLastCisVerdict(void);

/* Scheduler.  Frame is a pointer to the ISR frame (ow_hal_frame_t*) cast to
 * void* to avoid pulling in hal/idt.h into this public header. */
void          OwPsYield(void);
void          OwPsSchedulerTick(void* Frame);
void          OwPsScheduleNext(void);     /* block current thread, run next */
/* Shared scheduler-resume helper: install the correct IRQL CPU context and
 * KIRQL context (from live KDB binding, else reserved host context) before a
 * thread executes.  Called on every scheduler resume path. */
void          OwPsRestorePriorityContexts(OW_THREAD_OBJECT* Thr);
void          OwPsWakeThread(OW_THREAD_OBJECT* Thr);
/* Retire a prepared-but-undispatched thread: removes it from the ready queue
 * (if present) and marks it TERMINATED.  A thread that is already running is
 * left to the owning exit path.  Used by the KDB executor when an instance is
 * abandoned before its bound thread ever resumed. */
void          OwPsAbandonThread(uint32_t ThreadId, uint32_t ProcessId);
OW_THREAD_OBJECT* OwPsGetCurrentThread(void);
OW_THREAD_OBJECT* OwPsGetThreadByIndex(uint32_t Index);
OW_PROCESS_OBJECT* OwPsGetProcessById(uint32_t ProcessId);
uint32_t           OwPsGetProcessCount(void);
OW_PROCESS_OBJECT* OwPsGetProcessByIndex(uint32_t Index);
OW_PROCESS_OBJECT* OwPsFindProcessByName(const char* Name);
OW_STATUS          OwPsSignalProcess(uint32_t ProcessId, uint32_t Signal);
OW_STATUS          OwPsTerminateProcessById(uint32_t ProcessId, uint64_t ExitStatus);
uint32_t      OwPsGetTickCount(void);

/* ---- Assembly primitives (ps/switch.S) ---------------------------------- */
void          ow_ps_capture_frame(OW_THREAD_CONTEXT* Dst);
void          ow_ps_resume_thread(OW_THREAD_CONTEXT* Ctx);
void          ow_ps_switch(OW_THREAD_CONTEXT* Old, OW_THREAD_CONTEXT* New);
void          ow_ps_cold_thread_entry(void);  /* Noreturn trampoline */

/* Internal C entry for cold threads (called from ow_ps_cold_thread_entry). */
void          OwPsThreadBootstrap(struct _OW_THREAD_OBJECT* Thread);

#endif /* OW_PS_H */
