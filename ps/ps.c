/* ps.c - NT-like Process / Thread subsystem + Round-Robin Scheduler
 *
 * Non-POSIX, zero-allocation design: all tables and stacks are static.
 * The scheduler is a simple round-robin with configurable quantum (ticks).
 * Preemption is provided by the PIT IRQ0 tick (100 Hz); cooperative yield
 * is available via OwPsYield() and the OW_SYS_PS_YIELD system call.
 *
 * C99 freestanding.  No dynamic heap allocation.  */
#include "../inc/ow_ps.h"
#include "../inc/ow_sync.h"
#include "../inc/ow_dpc.h"
#include "../inc/ow_hal.h"
#include "../inc/ow_io.h"
#include "../inc/ow_mem.h"
#include "../inc/ow_kprintf.h"
#include "../inc/ow_diag.h"
#include "../inc/ow_kdb.h"
#include "../kirql/ow_kirql_internal.h"
#include "../hal/idt.h"
#if defined(__aarch64__)
#include "../arch/aarch64/include/asm/ow_aarch64_frame.h"
/* AArch64 preempt-resume trampoline (arch/aarch64/hal/interrupts_aarch64.S). */
void ow_aarch64_eret_restore(void *frame);
extern uint64_t ow_mmu_clone_kernel_l0(void);
extern void ow_mmu_switch_ttbr0(uint64_t phys);
extern uint64_t ow_mmu_current_ttbr0(void);
static uint64_t s_aarch64_boot_ttbr0;
static void ow_ps_aarch64_switch_as(uint32_t ProcessId) {
    OW_PROCESS_OBJECT *p;
    uint64_t ttbr0;
    if (s_aarch64_boot_ttbr0 == 0) s_aarch64_boot_ttbr0 = ow_mmu_current_ttbr0();
    ttbr0 = s_aarch64_boot_ttbr0;
    p = OwPsGetProcessById(ProcessId);
    if (p && p->Pml4Phys != 0) {
        ttbr0 = p->Pml4Phys;
    } else if (p) {
        ow_kprintf("[PS] AArch64: process %u has no Pml4Phys, using boot TTBR0\r\n", (unsigned)ProcessId);
    }
    if (ttbr0 != 0) ow_mmu_switch_ttbr0(ttbr0);
}

uint32_t OwPsProcessGetId(void *Proc) {
    OW_PROCESS_OBJECT* p = (OW_PROCESS_OBJECT*)Proc;
    return p ? p->ProcessId : 0;
}

uint64_t OwPsProcessGetEntryPoint(void *Proc) {
    OW_PROCESS_OBJECT* p = (OW_PROCESS_OBJECT*)Proc;
    return p ? p->EntryPoint : 0;
}

bool OwPsEnsureProcessFrameRun(uint32_t ProcessId) {
    OW_PROCESS_OBJECT* p = OwPsGetProcessById(ProcessId);
    if (!p) return false;
    if (p->FrameRun.Pages != 0) return true;
    return OwMemReserveFrameRun(&p->FrameRun, OW_FRAME_RUN_PAGES) != 0;
}

uint64_t OwPsGetProcessPageRoot(uint32_t ProcessId) {
    OW_PROCESS_OBJECT *p = OwPsGetProcessById(ProcessId);
    if (p && p->Pml4Phys != 0) return p->Pml4Phys;
    return ow_mmu_current_ttbr0();
}
#endif

/* ---- Static tables ---------------------------------------------------- */
static OW_PROCESS_OBJECT s_Procs[OW_PS_MAX_PROCESSES];
static OW_THREAD_OBJECT  s_Threads[OW_PS_MAX_THREADS];

/* Per-thread kernel stacks (16 KiB each, 16-byte aligned).
 * 256 * 16 KiB = 4 MiB in BSS.  */
static uint8_t s_StackPool[OW_PS_MAX_THREADS][OW_PS_KERNEL_STACK]
    __attribute__((aligned(4096)));

/* ---- Scheduler state -------------------------------------------------- */
static OW_THREAD_OBJECT*  s_CurrentThread;
static OW_THREAD_OBJECT*  s_ReadyHead;
static OW_THREAD_OBJECT*  s_ReadyTail;
static uint32_t           s_TickCount;
static uint32_t           s_NextTid = 1;   /* TID 0 = system thread */
static uint32_t           s_NextPid  = OW_PS_PID_INIT; /* PID 0 = kernel, PID 1 = owinit */
/* Read only from OwPsStartScheduler (kernel builds) and the AArch64 tick
 * guard; declare under the same conditions so host builds do not carry a
 * set-but-unused variable (clang -Werror). */
#if !defined(OW_HOST_HAL) || defined(__aarch64__)
static volatile uint32_t  s_SchedulerStarted = 0;
#endif

/* ---- Ready queue (intrusive singly-linked via NextReady) -------------- */
static void ready_enqueue(OW_THREAD_OBJECT* Thr) {
    Thr->NextReady = (void*)0;
    if (!s_ReadyTail) {
        s_ReadyHead = Thr;
        s_ReadyTail = Thr;
    } else {
        s_ReadyTail->NextReady = Thr;
        s_ReadyTail = Thr;
    }
}

static OW_THREAD_OBJECT* ready_dequeue(void) {
    OW_THREAD_OBJECT* Thr = s_ReadyHead;
    if (!Thr) return (void*)0;
    s_ReadyHead = Thr->NextReady;
    if (!s_ReadyHead) s_ReadyTail = (void*)0;
    Thr->NextReady = (void*)0;
    return Thr;
}

/* ---- ISR-frame -> context copy ---------------------------------------- */
static void OwPsFrameToContext(void* Frame, OW_THREAD_CONTEXT* Ctx) {
#if defined(__aarch64__)
    /* AArch64 preempted-thread capture: keep the real trap frame on the
     * thread's kernel stack and record a "frame-resume" descriptor.
     * Cs==1 is the AArch64 frame-resume marker (x86 uses real CS selectors). */
    {
        uint64_t sp_el0 = 0;
        __asm__ volatile("mrs %0, sp_el0" : "=r"(sp_el0));
        Ctx->ResumeRsp = (uint64_t)(uintptr_t)Frame;
        Ctx->Rip       = (uint64_t)(uintptr_t)ow_aarch64_eret_restore;
        Ctx->Cs        = 1u; /* AArch64 frame-resume */
        Ctx->Rflags    = ((const ow_aarch64_frame_t *)Frame)->spsr_el1;
        /* Store SP_EL0 for EL0 resume; frame->sp is kernel SP_EL1 at trap. */
        Ctx->RspSlot   = sp_el0;
        Ctx->SsSlot    = 0;
        Ctx->Vector    = 0;
        Ctx->ErrorCode = 0;
    }
    return;
#else
    const ow_hal_frame_t* f = (const ow_hal_frame_t*)Frame;
    Ctx->Gpr[0]  = f->Rax;
    Ctx->Gpr[1]  = f->Rcx;
    Ctx->Gpr[2]  = f->Rdx;
    Ctx->Gpr[3]  = f->Rsi;
    Ctx->Gpr[4]  = f->Rdi;
    Ctx->Gpr[5]  = f->R8;
    Ctx->Gpr[6]  = f->R9;
    Ctx->Gpr[7]  = f->R10;
    Ctx->Gpr[8]  = f->R11;
    Ctx->Gpr[9]  = f->Rbp;
    Ctx->Gpr[10] = f->Rbx;
    Ctx->Gpr[11] = f->R12;
    Ctx->Gpr[12] = f->R13;
    Ctx->Gpr[13] = f->R14;
    Ctx->Gpr[14] = f->R15;
    Ctx->Rip     = f->Rip;
    Ctx->Cs      = f->Cs;
    Ctx->Vector     = 0;
    Ctx->ErrorCode  = 0;
    Ctx->ResumeRsp = f->Rsp;
    if ((f->Cs & 0xFFF8u) == 0x18u) {
        /* User-mode capture: the hardware pushed the CPL3 frame onto the
         * kernel stack (f->Rsp); resume must land back on that user stack
         * with the user data selector (RPL3 stamped on selectors so iretq
         * re-enters ring 3).  Keep IF set: a 64-bit IRETQ may re-arm IF when
         * returning to a lower-privileged ring, and that is what lets the PIT
         * tick preempt a CPL3 thread. */
        Ctx->Rflags  = f->Rflags | 0x200u;
        Ctx->SsSlot    = f->Ss ? f->Ss : 0x23u;
    } else {
        /* Kernel-mode capture: ResumeRsp points back into the interrupted
         * thread's kernel stack (f->Rsp).  Ring 0 also resumes with IF on. */
        Ctx->Rflags  = f->Rflags | 0x200u;
        Ctx->SsSlot    = 0x10u;
    }
    Ctx->RspSlot = 0;
#endif
}

/* ---- Internal: cold-thread context init --------------------------------
 * Sets up a brand-new thread context so that ow_ps_resume_thread will
 * jump to ow_ps_cold_thread_entry on the thread's kernel stack.         */
static void OwPsInitColdContext(OW_THREAD_OBJECT* Thr) {
    OW_THREAD_CONTEXT* C = &Thr->Context;
    uint64_t stack_top = Thr->StackBase + Thr->StackSize;

    ow_memset(C, 0, sizeof(*C));

#if defined(__aarch64__)
    /* AArch64 voluntary-resume context (Cs==0).  switch_aarch64.S restores
     * SP=ResumeRsp, x19..x30 from Gpr[0..11], DAIF from Rflags, br Rip. */
    C->ResumeRsp = (stack_top - 16u) & ~(uint64_t)0xFu; /* 16-byte aligned */
    C->Rip = (uint64_t)(uintptr_t)ow_ps_cold_thread_entry;
    C->Cs  = 0;          /* voluntary (callee-saved) resume */
    C->Rflags = 0;       /* DAIF=0 => IRQs enabled on resume */
    /* Gpr[0] = x19 = thread object pointer (cold entry passes to trampoline). */
    C->Gpr[0] = (uint64_t)(uintptr_t)Thr;
#else
    /* ResumeRsp: top of kernel stack minus 8 for ABI alignment.
     * After iretq, RSP = ResumeRsp.  The cold entry does "call" which
     * pushes 8 bytes, so RSP needs to be 8-above a 16-byte boundary. */
    C->ResumeRsp = stack_top - 8u;

    /* Rip = cold trampoline. */
    C->Rip = (uint64_t)(uintptr_t)ow_ps_cold_thread_entry;
    C->Cs  = 0x08u;
    C->SsSlot = 0x10u;
    C->Rflags = 0x202u;  /* IF set */

    /* Gpr[11] = R12 = thread object pointer (cold entry passes it as
     * first C argument via r12 -> rdi). */
    C->Gpr[11] = (uint64_t)(uintptr_t)Thr;
#endif
}

/* ====================================================================== */
OW_STATUS OwPsInitialize(void) {
    ow_memset(s_Procs,   0, sizeof(s_Procs));
    ow_memset(s_Threads, 0, sizeof(s_Threads));

    s_CurrentThread = (void*)0;
    s_ReadyHead     = (void*)0;
    s_ReadyTail     = (void*)0;
    s_TickCount     = 0;
    s_NextTid       = 1;
    /* PID 0 = kernel, PID 1 reserved for owinit (the first process
     * created after the subsystem comes up), then 2, 3, ... */
    s_NextPid       = OW_PS_PID_INIT;

    /* Process 0: kernel (boot context). */
    {
        OW_PROCESS_OBJECT* P = &s_Procs[0];
        P->ProcessId      = OW_PS_PID_KERNEL;
        P->State          = OW_PS_PROC_RUNNING;
        P->ParentProcessId= OW_PS_PID_KERNEL;
        P->ExitStatus     = 0;
        P->EntryPoint     = 0;
        P->VadRoot        = (void*)0;
        P->ThreadCount    = 1;
        P->PrimaryThreadId= OW_PS_TID_SYSTEM;
        /* The idle process is the first thing that ever resumes under a
         * non-boot CR3, so it is the canary for the mirroring invariant: if
         * the root is wrong, the very first scheduler tick triple-faults. */
        P->Pml4Phys      = OwMemCreateAddressSpace();
        ow_memcpy(P->Header.Name, "Kernel", 7);
        /* The kernel effect is the superuser. */
        P->Uid           = OW_PS_UID_ROOT;
        P->Gid           = OW_PS_GID_ROOT;
    }

    /* Thread 0: system / shell thread (boot context). */
    {
        OW_THREAD_OBJECT* T = &s_Threads[0];
        T->Tid          = OW_PS_TID_SYSTEM;
        T->ProcessId    = OW_PS_PID_KERNEL;
        T->State        = OW_THR_RUNNING;
        T->StackBase    = 0;
        T->StackSize    = 0;
        T->EntryFunction= 0;
        T->EntryArg     = 0;
        T->Quantum      = OW_PS_DEFAULT_QUANTUM;
        T->NextReady    = (void*)0;
        ow_memcpy(T->Header.Name, "System", 7);
        s_CurrentThread = T;
    }

    /* Zero the stack pool (it's in BSS, but be explicit). */
    ow_memset(s_StackPool, 0, sizeof(s_StackPool));

    OwDiagLogFinished("PS Init", OW_C_PS_READY);
    ow_kprintf("[PS] process/thread subsystem initialized (max %u procs, %u threads)\r\n",
               (unsigned)OW_PS_MAX_PROCESSES, (unsigned)OW_PS_MAX_THREADS);
    return OW_SUCCESS;
}

/* ====================================================================== */
/* OwPsCaptureBootContext - snapshot current CPU state into Thread 0      */
/* ====================================================================== */
void OwPsCaptureBootContext(void) {
    OW_THREAD_OBJECT* T = &s_Threads[0];
    ow_ps_capture_frame(&T->Context);
    ow_kprintf("[PS] boot context captured (thread 0)\r\n");
}

/* ====================================================================== */
/* OwPsStartScheduler - unmask PIC IRQ0, arm PIT, enable interrupts      */
/* ====================================================================== */
void OwPsStartScheduler(void) {
#ifndef OW_HOST_HAL
    if (s_SchedulerStarted) return;
    s_SchedulerStarted = 1;
#if defined(__aarch64__)
    /* AArch64: timer (CNTP, GIC PPI 30) is already armed and IRQs unmasked by
     * the AArch64 boot entry (ow_arch64_full_main).  The per-ISA IRQ handler
     * delivers the saved trap frame to OwPsSchedulerTick. */
#else
    /* Remap the 8259 PIC so IRQ0-7 -> vectors 0x20-0x27 and IRQ8-15 ->
     * 0x28-0x2F (nothing in the kernel did this yet; without it IRQ0 would
     * collide with CPU exception vectors). Standard ICW1..ICW4 sequence. */
    ow_outb(0x20u, 0x11u);            /* ICW1: init, expect ICW4 */
    ow_outb(0xA0u, 0x11u);
    ow_outb(0x21u, 0x20u);            /* ICW2: master base 0x20 */
    ow_outb(0xA1u, 0x28u);            /* ICW2: slave base 0x28  */
    ow_outb(0x21u, 0x04u);            /* ICW3: slave on IRQ2    */
    ow_outb(0xA1u, 0x02u);            /* ICW3: slave identity   */
    ow_outb(0x21u, 0x01u);            /* ICW4: 8086 mode        */
    ow_outb(0xA1u, 0x01u);

    /* Unmask IRQ0 (timer) in the 8259 PIC master, mask everything else. */
    ow_outb(0x21u, 0xFEu);
    ow_outb(0xA1u, 0xFFu);

    /* Arm PIT channel 0: mode 3 (square wave), lobyte/hibyte.
     * Divisor = 1193180 / 100 = 11931  -> 100 Hz tick. */
    ow_outb(0x43u, 0x36u);            /* ch0, lobyte/hibyte, mode 3 */
    ow_outb(0x40u, (uint8_t)(11931u & 0xFFu));
    ow_outb(0x40u, (uint8_t)(11931u >> 8));

    /* Enable interrupts - the PIT will start firing immediately. */
    ow_sti();
#endif
#endif

    OwDiagLogFinished("PS Scheduler", OW_C_PS_SCHEDULER_RUNNING);
#if defined(__aarch64__)
    ow_kprintf("[PS] scheduler started (AArch64 timer tick)\r\n");
#else
    ow_kprintf("[PS] scheduler started (100 Hz)\r\n");
#endif
}

/* ====================================================================== */
/* OwPsCreateProcess - allocate a process slot, set up header             */
/* ====================================================================== */
OW_PROCESS_OBJECT* OwPsCreateProcess(const char* Name, uint32_t ParentPid) {
    uint32_t i;
    OW_PROCESS_OBJECT* P = (void*)0;

    for (i = 0; i < OW_PS_MAX_PROCESSES; i++) {
        if (s_Procs[i].ProcessId == 0 && s_Procs[i].State == OW_PS_PROC_CREATED) {
            P = &s_Procs[i];
            break;
        }
    }
    if (!P) {
        ow_kprintf("[PS] process table full\r\n");
        return (void*)0;
    }

    P->ProcessId      = s_NextPid++;
    P->State          = OW_PS_PROC_CREATED;
    P->ParentProcessId= ParentPid;
    P->ExitStatus     = 0;
    P->EntryPoint     = 0;
    P->VadRoot        = (void*)0;
    P->ThreadCount    = 0;
    P->PrimaryThreadId= 0;
    { const char *nm = Name ? Name : "process"; uint32_t ni=0; while (nm[ni] && ni+1<sizeof(P->Name)) { P->Name[ni]=nm[ni]; ni++; } P->Name[ni]='\0'; }

    /* Per-process user-space state.  Seeded here, inside the user window, so
     * a heap request from this process can only ever hand out an address in
     * this process's own window from the very first byte. */
    P->UserBrk        = OW_USER_HEAP_BASE;
    P->UserStackTop   = OW_USER_STACK_TOP;
    P->EntryReturn    = 0;

    /* Every process starts unprivileged.  OwPsLoadImage promotes it to root
     * for a BOOT or RECOVERY subsystem image, which is what lets the init
     * orchestrator and a userspace crash decoder reach the protected OWFS
     * objects while an ordinary application cannot. */
    P->Uid            = OW_PS_UID_USER;
    P->Gid            = OW_PS_GID_USER;

    /* Per-process CR3 root (Phase 2).  Built here rather than lazily in
     * OwPsCreateUserThread so that EVERY process owns a root, which is what
     * makes the "kernel half is mirrored in all directories" invariant
     * checkable by walking any two roots.  The root is a copy of the boot
     * identity map plus a private pdpt[0]/pd chain, so switching to it can
     * never remove the mapping for the code currently executing.  Returns 0
     * under OW_HOST_HAL, where OwPsPrepResume skips the CR3 write entirely. */
    P->Pml4Phys       = OwMemCreateAddressSpace();
    if (!P->Pml4Phys) {
        ow_kprintf("[PS] %s: address space allocation FAILED\r\n",
                   Name ? Name : "?");
    }

    /* Private frame run (Phase 3).  Reserved eagerly at creation so demand
     * paging never has to guess: every frame it later hands out is already
     * owned by this process alone, which is what makes two processes mapping
     * the same virtual address land on different physical pages.  A failure
     * here is not fatal -- the process simply cannot demand-page, and its
     * faults report OW_PF_STARVED instead. */
    {
        uint64_t run = OwMemReserveFrameRun(&P->FrameRun, OW_FRAME_RUN_PAGES);
        if (!run) {
            ow_kprintf("[PS] %s: frame run reservation FAILED\r\n",
                       Name ? Name : "?");
        }
    }

    if (Name) {
        uint32_t len = 0;
        while (Name[len] && len < OW_MAX_NAME - 1) { len++; }
        ow_memcpy(P->Header.Name, Name, len);
        P->Header.Name[len] = '\0';
    }

    ow_kprintf("[PS] %s: process created (PID %u)\r\n",
               Name ? Name : "?", (unsigned)P->ProcessId);
    return P;
}

/* ====================================================================== */
/* OwPsCreateThread - allocate a thread slot, set up cold context         */
/* ====================================================================== */
OW_THREAD_OBJECT* OwPsCreateThread(OW_PROCESS_OBJECT* Proc,
                                   uint64_t EntryFunction,
                                   uint64_t EntryArg) {
    uint32_t i;
    OW_THREAD_OBJECT* T = (void*)0;

    if (!Proc) return (void*)0;

    for (i = 0; i < OW_PS_MAX_THREADS; i++) {
        if (s_Threads[i].Tid == 0 && s_Threads[i].State == OW_THR_DORMANT) {
            T = &s_Threads[i];
            break;
        }
    }
    if (!T) {
        ow_kprintf("[PS] thread table full\r\n");
        return (void*)0;
    }

    T->Tid           = s_NextTid++;
    T->ProcessId     = Proc->ProcessId;
    T->State         = OW_THR_READY;
    T->EntryFunction = EntryFunction;
    T->EntryArg      = EntryArg;
    T->Quantum       = OW_PS_DEFAULT_QUANTUM;
    T->NextReady     = (void*)0;

    /* Assign kernel stack from the static pool. */
    T->StackBase = (uint64_t)(uintptr_t)&s_StackPool[i][0];
    T->StackSize = OW_PS_KERNEL_STACK;

    /* Build the cold-thread context so ow_ps_resume_thread will land at
     * ow_ps_cold_thread_entry on the thread's own kernel stack. */
    OwPsInitColdContext(T);

    if (Proc->ThreadCount == 0) {
        Proc->PrimaryThreadId = T->Tid;
    }
    Proc->ThreadCount++;

    /* Name the thread object. */
    {
        uint32_t nlen = 0;
        const char* pname = Proc->Header.Name;
        while (pname && pname[nlen] && nlen < OW_MAX_NAME - 8) { nlen++; }
        ow_memcpy(T->Header.Name, pname ? pname : "?", nlen);
        T->Header.Name[nlen] = 'T';
        /* Append TID as a simple decimal (max 5 digits). */
        {
            uint32_t v = T->Tid;
            char digits[6];
            int d = 0, j;
            do { digits[d++] = '0' + (char)(v % 10u); v /= 10u; } while (v > 0 && d < 6);
            for (j = 0; j < d; j++) T->Header.Name[nlen + 1 + j] = digits[d - 1 - j];
            T->Header.Name[nlen + 1 + (uint32_t)d] = '\0';
        }
    }

    /* Enqueue into the ready queue so the scheduler picks it up. */
    ready_enqueue(T);

    ow_kprintf("[PS] %s: thread %u created, entry 0x%llX\r\n",
               Proc->Header.Name, (unsigned)T->Tid,
               (unsigned long long)EntryFunction);
    return T;
}

/* ---- Resume preconditions ------------------------------------------------
 * Two things must be true before the CPU iretq's into a thread:
 *
 * 1. TSS.RSP0 must point at that thread's kernel stack, so its next trap
 *    (syscall or IRQ) lands on a clean stack.  This is driven by the thread's
 *    own StackSize, NOT by Context.Cs: Context.Cs is transient resume state
 *    that OwPsFrameToContext overwrites with the trapping context's CPL, so a
 *    Ring 3 thread preempted inside a syscall comes back stamped Cs=0x08.
 *    Keying off Cs made the write silently skip and left RSP0 pointing at a
 *    previous thread's stack, so the next trap ran on the wrong stack and
 *    overlapped another thread's frames.  RSP0 is consulted only on a CPL
 *    change into Ring 0, so writing it for a Ring 0 resume is harmless.
 *
 * 2. CR3 must hold the owning process's root, so the thread sees its own
 *    address space.  Every root mirrors the kernel half, so a switch between
 *    any two processes is safe; OwMemSetCurrentPml4 skips the write when the
 *    root is already active, which is the common case.  A process with no
 *    root (idle, or built before OwMemInitialize) falls back to the boot
 *    root, which is what CR3 already holds.
 */
/* Shared scheduler-resume helper: installs the correct IRQL CPU context and
 * KIRQL context for a thread that is about to run.  IRQL belongs to the CPU
 * (id 0 in this single-CPU build); KIRQL belongs to the application kernel that
 * owns the thread, resolved from the live KDB binding; unbound threads take the
 * reserved host KIRQL context.  The two domains are selected independently;
 * no host IRQL state is derived from a KIRQL value.  KIRQL mutable state is
 * per-context, so a resumed thread cannot inherit another thread's KIRQL.
 *
 * Called from every scheduler resume path (OwPsPrepResume for every switch,
 * and again after a cooperative context switch returns). */
void OwPsRestorePriorityContexts(OW_THREAD_OBJECT* Thr) {
    OW_KDB_BINDING binding;

    if (!Thr) return;

    OwIrqlSetCurrentContextId(0u);
    if (OwKdbFindBindingByThread(Thr->Tid, Thr->ProcessId, &binding)) {
        /* KDB-bound thread: its application-kernel execution context. */
        OwKirqlSetCurrentContext(binding.InstanceId);
    } else if (Thr->Tid != 0u) {
        /* Unbound host thread: a DEDICATED per-OS-thread host KIRQL context,
         * not shared mutable state.  Context ids are not slot indices; the
         * locked table allocates a slot.  Tid 0 (idle/boot) uses reserved host. */
        OwKirqlSetCurrentContext(OW_KIRQL_CONTEXT_THREAD_BASE + Thr->Tid);
    } else {
        OwKirqlSetCurrentContext(OW_KIRQL_CONTEXT_HOST);
    }
}

static void OwPsPrepResume(OW_THREAD_OBJECT* Thr) {
#ifndef OW_HOST_HAL
    OW_PROCESS_OBJECT* P;
#endif
    if (!Thr) return;

    /* Scheduler dispatch attribution.  OwPsPrepResume is the single resume
     * point every switch funnels through (timer tick, yield, exit, abandon), so
     * it is also the single point where a KAPA-bound thread's first real
     * dispatch is observable.  Binding lookup is by identifier, and a thread
     * with no live KDB binding takes the no-op path, so the normal
     * (shell/kernel) scheduler is untouched.  Under OW_HOST_HAL Thr is never a
     * bound KAPA thread, so this is inert in the host harness. */
    (void)OwKdbNotifyThreadDispatch(Thr->Tid, Thr->ProcessId);

    /* Interrupt-priority context attribution (shared helper, every resume path). */
    OwPsRestorePriorityContexts(Thr);

#ifndef OW_HOST_HAL
    if (Thr->StackSize != 0) {
        OwHalTssSetRsp0(Thr->StackBase + Thr->StackSize);
    }
    P = OwPsGetProcessById(Thr->ProcessId);
    if (P) {
        OwMemSetCurrentPml4(P->Pml4Phys ? P->Pml4Phys : OwMemGetCurrentPml4());
    }
#if defined(__aarch64__)
    ow_ps_aarch64_switch_as(Thr->ProcessId);
#endif
#endif
}

/* ====================================================================== */
/* OwPsCreateUserThread - allocate a thread slot whose cold context boots  */
/* DIRECTLY into Ring 3 at EntryAddress with a user-mode stack.            */
/* ====================================================================== */
OW_THREAD_OBJECT* OwPsCreateUserThread(OW_PROCESS_OBJECT* Proc,
                                       uint64_t EntryAddress,
                                       uint64_t UserStackTop) {
    /* No C-ABI return address: this is the "enter and never come back" form
     * used by the synthetic Ring 3 payload, whose tail is a self-loop. */
    OW_THREAD_OBJECT* T = OwPsCreateUserThreadFrame(Proc, EntryAddress,
                                                     UserStackTop, 0);
    if (T) {
        OwPsWakeThread(T);
    }
    return T;
}

/* ====================================================================== */
/* OwPsCreateUserThreadFrame - Ring 3 entry WITH a C-ABI return address     */
/* ====================================================================== */
/* The iretq frame is written at ResumeRsp, so on entry to CPL3 the user RSP is
 * ResumeRsp + 40 and [RSP] is the caller's return address.  Writing
 * ReturnAddress there is what makes `ret` from a loaded image's entry point
 * land on the process's exit trampoline rather than on stack garbage. */
OW_THREAD_OBJECT* OwPsCreateUserThreadFrame(OW_PROCESS_OBJECT* Proc,
                                            uint64_t EntryAddress,
                                            uint64_t ResumeRsp,
                                            uint64_t ReturnAddress) {
#ifdef OW_HOST_HAL
    (void)Proc; (void)EntryAddress; (void)ResumeRsp; (void)ReturnAddress;
    return (OW_THREAD_OBJECT*)0;
#else
    uint32_t i;
    OW_THREAD_OBJECT* T = (void*)0;

    if (!Proc) return (void*)0;

    /* Refuse a CPL3/EL0 entry point or user stack outside the user window. */
#if defined(__aarch64__)
    /* AArch64 uses the same guarded user window contract as x86. */
    if (!OwMemInUserWindow(EntryAddress) ||
        !OwMemInUserWindow(ResumeRsp)) {
        ow_kprintf("[PS] user thread entry/stack outside user window "
                   "(entry %llX, rsp %llX)\r\n",
                   (unsigned long long)EntryAddress,
                   (unsigned long long)ResumeRsp);
        return (void*)0;
    }
    if (ReturnAddress != 0u && !OwMemInUserWindow(ReturnAddress)) {
        ow_kprintf("[PS] user return address outside user window (%llX)\r\n",
                   (unsigned long long)ReturnAddress);
        return (void*)0;
    }
#else
    if (!OwMemInUserWindow(EntryAddress) ||
        !OwMemInUserWindow(ResumeRsp)) {
        ow_kprintf("[PS] user thread entry/stack outside user window "
                   "(entry %llX, rsp %llX)\r\n",
                   (unsigned long long)EntryAddress,
                   (unsigned long long)ResumeRsp);
        return (void*)0;
    }
    /* The return address sits just above the iretq frame, so it must be inside
     * the window too when one is supplied. */
    if (ReturnAddress != 0u && !OwMemInUserWindow(ReturnAddress)) {
        ow_kprintf("[PS] user return address outside user window (%llX)\r\n",
                   (unsigned long long)ReturnAddress);
        return (void*)0;
    }
#endif

    for (i = 0; i < OW_PS_MAX_THREADS; i++) {
        if (s_Threads[i].Tid == 0 && s_Threads[i].State == OW_THR_DORMANT) {
            T = &s_Threads[i];
            break;
        }
    }
    if (!T) {
        ow_kprintf("[PS] thread table full\r\n");
        return (void*)0;
    }

    T->Tid           = s_NextTid++;
    T->ProcessId     = Proc->ProcessId;
    /* Deliberately unpublished: the thread is created DORMANT and stays out of
     * the ready queue.  The caller publishes it with OwPsWakeThread() once its
     * own bookkeeping is complete (the CPL3 launch path out of
     * OwPsLaunchUserImageEx publishes only when asked), so a PIT preemption
     * cannot hand the CPU to a thread whose KDB binding is not yet in place. */
    T->State         = OW_THR_DORMANT;
    T->EntryFunction = EntryAddress;
    T->EntryArg      = ResumeRsp;
    T->Quantum       = OW_PS_DEFAULT_QUANTUM;
    T->NextReady     = (void*)0;

    T->StackBase = (uint64_t)(uintptr_t)&s_StackPool[i][0];
    T->StackSize = OW_PS_KERNEL_STACK;

    /* No cold trampoline: first resume enters user mode directly. */
    ow_memset(&T->Context, 0, sizeof(T->Context));
#if defined(__aarch64__)
    {
        /* Build an AArch64 EL0 trap frame on the thread's kernel stack.
         * Frame-resume (Cs==1) restores this frame via ow_aarch64_eret_restore.
         * SP_EL0 is restored from RspSlot by the AArch64 resume path. */
        uint64_t stack_top = (T->StackBase + T->StackSize) & ~(uint64_t)0xFu;
        ow_aarch64_frame_t *f = (ow_aarch64_frame_t *)(uintptr_t)(stack_top - sizeof(ow_aarch64_frame_t));
        ow_memset(f, 0, sizeof(*f));
        f->elr_el1  = EntryAddress;
        f->spsr_el1 = 0ull; /* EL0t, DAIF unmasked */
        f->sp       = stack_top;
        f->x[30]    = ReturnAddress;
        T->Context.ResumeRsp = (uint64_t)(uintptr_t)f;
        T->Context.Rip       = (uint64_t)(uintptr_t)ow_aarch64_eret_restore;
        T->Context.Cs        = 1u; /* AArch64 frame-resume */
        T->Context.Rflags    = 0ull;
        T->Context.RspSlot   = ResumeRsp; /* SP_EL0 (user stack top) */
        T->Context.SsSlot    = 0u;
    }
#else
    T->Context.ResumeRsp = ResumeRsp;   /* where the 5-word iretq frame goes */
    T->Context.Rip       = EntryAddress;
    T->Context.Cs        = 0x1Bu;       /* user code  (DPL3, RPL3) */
    T->Context.SsSlot    = 0x23u;       /* user data  (DPL3, RPL3) */
    T->Context.Rflags    = 0x202u;      /* IF on: PIT tick can preempt CPL3 */
#endif

    if (Proc->ThreadCount == 0) {
        Proc->PrimaryThreadId = T->Tid;
    }
    Proc->ThreadCount++;

    {
        uint32_t nlen = 0;
        const char* pname = Proc->Header.Name;
        while (pname && pname[nlen] && nlen < OW_MAX_NAME - 8) { nlen++; }
        ow_memcpy(T->Header.Name, pname ? pname : "?", nlen);
        T->Header.Name[nlen] = 'T';
        {
            uint32_t v = T->Tid;
            char digits[6];
            int d = 0, j;
            do { digits[d++] = '0' + (char)(v % 10u); v /= 10u; } while (v > 0 && d < 6);
            for (j = 0; j < d; j++) T->Header.Name[nlen + 1 + j] = digits[d - 1 - j];
            T->Header.Name[nlen + 1 + (uint32_t)d] = '\0';
        }
    }

    /* The caller publishes this thread to the scheduler (see the comment at
     * its creation site). */
    ow_kprintf("[PS] %s: USER thread %u created, ring3 entry 0x%llX stack 0x%llX root 0x%llX\r\n",
               Proc->Header.Name, (unsigned)T->Tid,
               (unsigned long long)EntryAddress,
               (unsigned long long)ResumeRsp,
               (unsigned long long)Proc->Pml4Phys);
    return T;
#endif
}

/* ====================================================================== */
/* OwPsBuildArgv - lay a process-entry argc/argv block into one user stack page */
/* ====================================================================== */
/* Pure on purpose: the ring-3 launcher is the only caller, but the part worth
 * testing -- bounds, alignment, the NULL terminator, per-argument length -- has
 * nothing to do with CR3, so it takes a plain byte buffer and the host harness
 * drives it directly.
 *
 * The block grows DOWN from the top of the page, exactly as an exec-time stack
 * does.  The launcher copies the page into the process's own frame and leaves
 * the C-ABI return slot just below this block:
 *
 *          page_top_va -> +------------------------+
 *                         | "arg0\0" .. "argN-1\0" |
 *                         | (8-byte aligned)       |
 *                         | argv[0..N-1]           |
 *                         | NULL                   |  <- *out_argv_va
 *                         +------------------------+
 *
 * Every subtraction is preceded by a bounds check against `base`, so an
 * over-long argument is a refusal and never an unsigned underflow that wraps the
 * cursor back to the top of the page. */
OW_STATUS OwPsBuildArgv(uint8_t* page, uint64_t page_top_va, int argc,
                        const char* const argv[], uint64_t* out_argv_va) {
    uint64_t base;
    uint64_t cursor;
    uint64_t str_va[OW_ARGV_MAX] = {0};
    int i;

    if (!page || !out_argv_va) return OW_ERR_NULL_POINTER;
    if (argc < 0 || argc > (int)OW_ARGV_MAX) return OW_ERR_INVALID_PARAM;
    if (argc > 0 && !argv) return OW_ERR_NULL_POINTER;
    if ((page_top_va & (uint64_t)(OW_PAGE_SIZE - 1u)) != 0u)
        return OW_ERR_INVALID_PARAM;

    base = page_top_va - (uint64_t)OW_PAGE_SIZE;
    cursor = page_top_va;

    /* 1. Strings, first argument at the highest address. */
    for (i = 0; i < argc; i++) {
        const char* s = argv[i];
        uint64_t len = 0u;
        uint64_t k;

        if (!s) return OW_ERR_NULL_POINTER;
        /* Bound the scan to the page BEFORE each read, so a string with no NUL
         * in the first page is refused rather than read past its end. */
        for (;;) {
            if (len >= (uint64_t)OW_PAGE_SIZE) return OW_ERR_INVALID_PARAM;
            if (s[len] == '\0') break;
            len++;
        }
        len++; /* include the NUL */
        if (cursor < base + len) return OW_ERR_INSUFFICIENT;
        cursor -= len;
        for (k = 0u; k < len; k++)
            page[(uint32_t)(cursor - base) + (uint32_t)k] = (uint8_t)s[k];
        str_va[i] = cursor;
    }

    /* 2. The argv[] array, 8-byte aligned, terminated by argv[argc] == NULL. */
    cursor &= ~(uint64_t)7u;
    if (cursor < base + (uint64_t)(argc + 1) * 8u) return OW_ERR_INSUFFICIENT;
    cursor -= 8u;
    {
        uint32_t k;
        for (k = 0u; k < 8u; k++) page[(uint32_t)(cursor - base) + k] = 0u;
    }
    for (i = argc - 1; i >= 0; i--) {
        uint32_t k;
        cursor -= 8u;
        for (k = 0u; k < 8u; k++)
            page[(uint32_t)(cursor - base) + k] =
                (uint8_t)(str_va[i] >> (uint8_t)(8u * k));
    }

    *out_argv_va = cursor;
    return OW_SUCCESS;
}

/* ====================================================================== */
/* OwPsLaunchUserImage - bring a loaded image to CPL3                       */
/* ====================================================================== */
/* Declare one VAD covering a range, refusing anything outside the window.  The
 * check is repeated here (not just in the loader) because the launcher can be
 * called on a process whose image was set up elsewhere. */
#ifndef OW_HOST_HAL
static OW_STATUS ps_declare_vad(OW_PROCESS_OBJECT* Proc, uint64_t Start,
                                uint64_t End, uint64_t Prot) {
    OW_VAD_NODE* vad;

    if (!OwMemIsUserWindow(Start) ||
        !OwMemIsUserWindow(End & ~(uint64_t)(OW_PAGE_SIZE - 1u))) {
        return OW_ERR_INVALID_PARAM;
    }
    vad = OwMemCreateVad(Start, End, Prot);
    if (!vad) return OW_ERR_INSUFFICIENT;
    return OwMemInsertVad(&Proc->VadRoot, vad);
}
#endif

/* ====================================================================== */
/* OwPsStampEntryArgs - seed the process-entry argument registers          */
/* ====================================================================== */
/* Every .owx is built by the MinGW-w64 GCC target (x86_64-w64-mingw32) and its
 * PE entry symbol is the compiled C `main` itself (linker `-e,<main>`, no CRT
 * startup and no shim), so the image reads its arguments per the Microsoft x64
 * ABI: RCX = argc, RDX = argv, R8 = envp (R9 = 4th arg, unused).  At CPL3 the
 * values arrive only through ow_ps_resume_thread, which restores the global
 * registers from Context.Gpr[] before iretq; the Gpr index order is fixed by
 * ps/switch.S, giving Gpr[1] = RCX, Gpr[2] = RDX, Gpr[5] = R8.
 *
 * Seeding the x86-64 SysV registers (RDI/RSI/RDX) instead is the bug this helper
 * replaces: RDI is never read by a MinGW image, so an argc of 4 placed there was
 * invisible while ECX still held the zeroed context default and every program
 * saw argc = 0.  Kept as a standalone function, outside the OW_HOST_HAL guard,
 * so the host harness can assert the exact slots the launcher writes without a
 * real user address space. */
void OwPsStampEntryArgs(OW_THREAD_CONTEXT* Context, int argc, uint64_t argv_va) {
    if (!Context) return;
#if defined(__aarch64__)
    /* AArch64 frame resume restores x0/x1 from frame slots (see switch/eret). */
    Context->Gpr[0] = (uint64_t)(uint32_t)argc; /* x0 = argc */
    Context->Gpr[1] = argv_va;                   /* x1 = argv */
#else
    Context->Gpr[1] = (uint64_t)(uint32_t)argc; /* RCX = argc     */
    Context->Gpr[2] = argv_va;                  /* RDX = &argv[0] */
    Context->Gpr[5] = 0u;                       /* R8  = envp     */
#endif
}

OW_STATUS OwPsLaunchUserImage(OW_PROCESS_OBJECT* Proc) {
    /* argv[0] is this process's own image name, which the loader already
     * bounded when it built Proc->Header.Name.  Kernel memory, copied again by
     * the launcher, so no user pointer is involved. */
    const char* argv[1];
    argv[0] = (Proc && Proc->Header.Name[0]) ? Proc->Header.Name : "owx";
    return OwPsLaunchUserImageEx(Proc, 1, argv, true);
}

OW_STATUS OwPsLaunchUserImageEx(OW_PROCESS_OBJECT* Proc, int argc,
                                const char* const argv[], bool Publish) {
#ifdef OW_HOST_HAL
    (void)Proc; (void)argc; (void)argv; (void)Publish;
    return OW_ERR_NOT_INITIALIZED;
#else
    uint64_t           resume_rsp;
    uint64_t           frame = 0;
    uint64_t           ret_frame = 0;
    uint64_t           top_frame = 0;
    uint64_t           argv_va = 0;
    int                launch_argc = 0;
    uint32_t           i;
    OW_THREAD_OBJECT*  T;

    if (!Proc) return OW_ERR_NULL_POINTER;
    if (!Proc->EntryPoint || !OwMemInUserWindow(Proc->EntryPoint)) {
        ow_kprintf("[PS] %s: image entry 0x%llX not in user window\r\n",
                   Proc->Header.Name,
                   (unsigned long long)Proc->EntryPoint);
        return OW_ERR_INVALID_PARAM;
    }

    /* Stack: NX, because a stack page that can be executed is a page an
     * attacker-chosen pointer can be aimed at. */
    for (i = 0; i < (uint32_t)OW_USER_STACK_PAGES; i++) {
        uint64_t page = OW_USER_STACK_TOP - (uint64_t)i * OW_PAGE_SIZE;
        OW_STATUS st = ps_declare_vad(Proc, page, page + OW_PAGE_SIZE - 1u,
                                      OW_PAGE_USER_RW_NX);
        if (ow_status_error(st)) return st;
    }
    /* Guard band immediately below: declared with no PRESENT bit, so it can
     * never be faulted in and a hit ends the task instead. */
    {
        OW_STATUS st = ps_declare_vad(Proc, OW_USER_GUARD_BASE,
                                      OW_USER_STACK_LO - 1u, 0u);
        if (ow_status_error(st)) return st;
    }

    /* Build the initial user stack.
     *
     *   user_rsp -> [ exit trampoline ]       <- C-ABI return address
     *              [ ... free stack ... ]
     *   ResumeRsp-40  [ iretq operand ]       <- built by ow_ps_resume_thread
     *
     * `ResumeRsp` is the stack pointer the thread will hold once iretq
     * retires, not the address of a frame written by hand: ow_ps_resume_thread
     * builds [rip][cs][rflags][rsp][ss] itself at ResumeRsp-40.  So a `ret`
     * out of the image entry must find the trampoline at [ResumeRsp] exactly
     * as the C calling convention requires (both SysV and MS x64 place the
     * return address at [RSP] on entry), which also keeps the whole landing
     * zone contiguous with the free stack below it. */
#if defined(__aarch64__)
    /* AArch64: keep SP 16-byte aligned; return uses LR/x30, not stack slot. */
    resume_rsp = (Proc->UserStackTop - 16u) & ~(uint64_t)0xFu;
#else
    resume_rsp = Proc->UserStackTop - 8u;
#endif

    /* Map the initial user stack pages eagerly (return-slot/argv frames need
     * kernel writes before first user entry). The remainder is demand-paged on
     * first access via VAD + OwPfTryResolve (AArch64 and x86). */
    {
        uint32_t eager = (uint32_t)OW_USER_STACK_PAGES;
#if defined(__aarch64__)
        /* Map initial stack pages eagerly; rest fault in via VAD demand paging. */
        if (eager > 32u) eager = 32u;
#endif
    for (i = 0; i < eager; i++) {
        uint64_t page = Proc->UserStackTop - (uint64_t)i * OW_PAGE_SIZE;
        OW_VAD_NODE* v;

        if (ow_status_error(OwMemRunCharge(&Proc->FrameRun, &frame))) {
            return OW_ERR_INSUFFICIENT;
        }
#if defined(__aarch64__)
        {
            extern int ow_mmu_map_page_in_root(uint64_t root_phys, uint64_t va, uint64_t pa,
                                               int user, int executable, int writable);
            if (ow_mmu_map_page_in_root(Proc->Pml4Phys, page, frame, 1, 0, 1) != 0) {
                (void)OwMemRunRelease(&Proc->FrameRun, frame);
                return OW_ERR_INSUFFICIENT;
            }
        }
#else
        if (ow_status_error(OwMemMapPage(Proc->Pml4Phys, page, frame,
                                         OW_PAGE_USER_RW_NX))) {
            (void)OwMemRunRelease(&Proc->FrameRun, frame);
            return OW_ERR_INSUFFICIENT;
        }
#endif
        /* Mark the page backed so a later demand fault here is refused rather
         * than double-charged. */
        v = OwMemFindVad(Proc->VadRoot, page);
        if (v) { v->FirstFrame = frame; v->CommitCharge = 1u; }

        /* Remember the frame backing the return slot, so it can be seeded
         * through the physical address rather than the virtual one. */
        if ((resume_rsp & ~(uint64_t)(OW_PAGE_SIZE - 1u)) == page) {
            ret_frame = frame;
        }
        /* And the frame backing the TOP page: the argv block lives there,
         * above the initial RSP, which is what lets it outlive the program's
         * own pushes (the stack grows down from rsp, away from the block). */
        if (page == (uint64_t)Proc->UserStackTop) {
            top_frame = frame;
        }
    }
    }

    if (Proc->EntryReturn) {
        uint64_t slot;

        if (!ret_frame) return OW_ERR_INVALID_PARAM;
        /* Seed the C-ABI return slot through the FRAME, not through the user
         * virtual address.  At this point CR3 is still the kernel's root, so a
         * store to `resume_rsp` would land in whatever the kernel happens to
         * map at that address -- a different physical page entirely -- and the
         * process would later `ret` into the zeros it finds in its own frame.
         * Physical memory is identity mapped, so writing frame + offset is
         * unambiguous and touches exactly the bytes the process will read. */
        slot = ret_frame + (resume_rsp & (uint64_t)(OW_PAGE_SIZE - 1u));
        *(volatile uint64_t*)(uintptr_t)slot = Proc->EntryReturn;
    }

    /* argv: build the block in a scratch page, then copy it into the top stack
     * page's FRAME for the same reason the return slot is written through the
     * frame -- CR3 is still the kernel's here, so a store to the process's
     * virtual address would resolve through the wrong tables.  A build failure
     * is not fatal: the program is entered with argc=0 and argv[0]==NULL, a
     * documented, safe state, rather than being stranded un-launched. */
    {
        static uint8_t s_argv_page[OW_PAGE_SIZE];
        const uint64_t stack_top_va =
            (uint64_t)Proc->UserStackTop + (uint64_t)OW_PAGE_SIZE;
        OW_STATUS ast =
            OwPsBuildArgv(s_argv_page, stack_top_va, argc, argv, &argv_va);

        if (ow_status_success(ast) && top_frame != 0u) {
            volatile uint8_t* dst = (volatile uint8_t*)(uintptr_t)top_frame;
            const uint8_t*    src = s_argv_page;
            uint32_t k;
            for (k = 0u; k < (uint32_t)OW_PAGE_SIZE; k++) dst[k] = src[k];
            launch_argc = argc;
        } else {
            ow_kprintf("[PS] %s: argv build failed (st=0x%X); entering argc=0\r\n",
                       Proc->Header.Name, (unsigned)ast);
            argv_va = 0u;
            launch_argc = 0;
        }
    }

    T = OwPsCreateUserThreadFrame(Proc, Proc->EntryPoint, resume_rsp,
                                  Proc->EntryReturn);
    if (!T) return OW_ERR_INSUFFICIENT;

    /* Hand the program its arguments the way its compiler expects to read them.
     * OwPsStampEntryArgs owns the exact Microsoft x64 slot mapping and explains
     * why a MinGW-built .owx needs it rather than the x86-64 SysV registers. */
    OwPsStampEntryArgs(&T->Context, launch_argc, argv_va);
#if defined(__aarch64__)
    /* AArch64 frame-resume restores x0/x1 from the trap frame, not Context.Gpr. */
    if (T->Context.Cs == 1u && T->Context.ResumeRsp != 0u) {
        ow_aarch64_frame_t *f = (ow_aarch64_frame_t *)(uintptr_t)T->Context.ResumeRsp;
        f->x[0] = (uint64_t)(uint32_t)launch_argc;
        f->x[1] = argv_va;
        f->x[30] = Proc->EntryReturn; /* LR = exit trampoline */
        f->elr_el1 = Proc->EntryPoint;
    }
#endif

    ow_kprintf("[PS] %s: image entered at CPL3, rsp 0x%llX, exit 0x%llX\r\n",
               Proc->Header.Name,
               (unsigned long long)resume_rsp,
               (unsigned long long)Proc->EntryReturn);

    /* Publish only when asked.  The KAPA executor path passes false so it can
     * bind the instance to this exact thread before any CPU can reach it; the
     * spawn paths pass true and get the classic behavior. */
    if (Publish) {
        OwPsWakeThread(T);
    }
    return OW_SUCCESS;
#endif
}

/* ====================================================================== */
/* OwPsExitThread - terminate current thread, resume next or halt         */
/* ====================================================================== */
void OwPsExitThread(uint64_t ExitStatus) {
    OW_THREAD_OBJECT* cur;
    OW_THREAD_OBJECT* next;

    /* FIX: make the entire terminate+switch critical section atomic against
     * the preemption tick.  While IF=1, a tick whose quantum slice has just
     * expired could preempt the dying thread here, capture the exit code as
     * if it were a live preemption, and re-queue this terminated thread. */
    ow_cli();

    cur = s_CurrentThread;
    if (!cur) {
        ow_kprintf("[PS] exit: no current thread\r\n");
        ow_hlt_loop();
    }

    (void)ExitStatus;
    cur->State = OW_THR_TERMINATED;
    ow_kprintf("[EX] tid=%u\r\n", (unsigned)cur->Tid);

    /* Abandon any mutexes this thread still owns (NT mutant semantics:
     * waiters wake with OW_WAIT_ABANDONED). */
    KeOnThreadExit(cur);

    /* Decrement the owning process' thread count. */
    {
        uint32_t i;
        for (i = 0; i < OW_PS_MAX_PROCESSES; i++) {
            if (s_Procs[i].ProcessId == cur->ProcessId) {
                if (s_Procs[i].ThreadCount > 0)
                    s_Procs[i].ThreadCount--;
                break;
            }
        }
    }

    /* Attribute the exit outcome to the owning KDB instance, if any.  Only a
     * thread that still holds a live KDB binding reaches this; the lookup is
     * by identifier and takes the no-op path for every unbound thread, so the
     * kernel's own boot/shell thread and ordinary spawns are untouched. */
    (void)OwKdbNotifyThreadExit(cur->Tid, cur->ProcessId, ExitStatus);

    /* Release this thread's dedicated per-OS-thread host KIRQL context so a
     * reused slot cannot inherit stale state. */
    OwKirqlContextRelease(OW_KIRQL_CONTEXT_THREAD_BASE + cur->Tid);

    next = ready_dequeue();
    if (next) {
        s_CurrentThread = next;
        next->State = OW_THR_RUNNING;
        next->Quantum = OW_PS_DEFAULT_QUANTUM;
        OwPsPrepResume(next);
#if defined(__aarch64__)
        ow_ps_aarch64_switch_as(next->ProcessId);
#endif
        ow_ps_resume_thread(&next->Context);
        /* Never returns. */
    }

    /* No ready threads left. */
    ow_kprintf("[PS] last thread terminated, halting\r\n");
    ow_hlt_loop();
}

/* ====================================================================== */
/* Recycle a process's VAD nodes back to the pool.  The frame run and the
 * private page-table pages come from the bump arena and can never be
 * returned, but the VAD tree is pool-allocated, so a create/terminate cycle
 * must not strand pool slots either.  OwPsTerminateProcess is the single
 * point every teardown funnels through, so doing it here covers both spawn
 * and fault paths.  The process is dead, so nothing can reference its tree
 * any more.  Iterative pre-order walk with an explicit stack bounded by the
 * AVL height bound -- no recursion on the kernel stack. */
static void ps_free_vad_tree(OW_VAD_NODE** Root) {
    OW_VAD_NODE* stack[32];
    uint32_t sp = 0u;

    if (!Root || !*Root) {
        return;
    }
    stack[sp++] = *Root;
    while (sp > 0u) {
        OW_VAD_NODE* n = stack[--sp];
        if (n->LeftChild && sp < 32u) {
            stack[sp++] = n->LeftChild;
        }
        if (n->RightChild && sp < 32u) {
            stack[sp++] = n->RightChild;
        }
        OwMemFreeVad(n);
    }
    *Root = (OW_VAD_NODE*)0;
}

/* ====================================================================== */
/* OwPsTerminateProcess - mark process terminated (MVP: just log)         */
/* ====================================================================== */
void OwPsTerminateProcess(OW_PROCESS_OBJECT* Proc, uint64_t ExitStatus) {
    if (!Proc) return;
    Proc->State = OW_PS_PROC_TERMINATED;
    Proc->ExitStatus = ExitStatus;

    /* Give the commit charge back before the slot can be reused.  Leaving a
     * charge behind on a terminated process would let repeated
     * create/terminate cycles walk the global ceiling down to nothing and
     * starve live processes of demand paging.  The frames themselves are not
     * returned to the bump arena, but they are zeroed, so nothing leaks. */
    OwMemRunReleaseAll(&Proc->FrameRun);
    Proc->FrameRun.Base = 0;
    Proc->FrameRun.Pages = 0;
    Proc->FrameRun.Committed = 0;

    /* Recycle the VAD tree to the pool: the one process-owned structure that
     * is not bump-arena.  The frames are already zeroed by RunReleaseAll, and
     * the private page-table pages are never recycled in this allocator
     * (documented limitation). */
    ps_free_vad_tree(&Proc->VadRoot);

    ow_kprintf("[PS] %s: process terminated (PID %u, exit %llu)\r\n",
               Proc->Header.Name, (unsigned)Proc->ProcessId,
               (unsigned long long)ExitStatus);
}

/* ====================================================================== */
/* OwPsYield - cooperative yield to next ready thread                     */
/* ====================================================================== */
void OwPsYield(void) {
    OW_THREAD_OBJECT* cur = s_CurrentThread;
    OW_THREAD_OBJECT* next;

    if (!cur) return;

    /* Peek at the head of the ready queue. */
    next = s_ReadyHead;
    if (!next || next == cur) return;

    /* Pull the next thread out of the queue, then re-queue ourselves. */
    (void)ready_dequeue();

    cur->State = OW_THR_READY;
    ready_enqueue(cur);

    s_CurrentThread = next;
    next->State = OW_THR_RUNNING;
    next->Quantum = OW_PS_DEFAULT_QUANTUM;

    OwPsPrepResume(next);
    ow_ps_switch(&cur->Context, &next->Context);
    /* Returns here when this thread is later resumed.  Another thread ran in
     * between, so re-install this thread's IRQL CPU context and KIRQL context
     * before continuing. */
    OwPsRestorePriorityContexts(cur);
    cur->Quantum = OW_PS_DEFAULT_QUANTUM;
}

/* ====================================================================== */
/* OwPsSchedulerTick - called from PIT IRQ0 ISR (vector 0x20)            */
/*   Frame = pointer to the ow_hal_frame_t on the interrupt stack.        */
/* ====================================================================== */
void OwPsSchedulerTick(void* Frame) {
    OW_THREAD_OBJECT* cur;
    OW_THREAD_OBJECT* next;

    s_TickCount++;
#if defined(__aarch64__)
    if (!s_SchedulerStarted) return;
#endif

    /* Fire due dispatcher timers and wake waiters. */
    OwPsTickTimers();
    /* Wake threads whose block timeout expired. */
    OwPsCheckTimeouts();
    /* Drain the deferred-procedure-call queue (softirq/workqueue analog). */
    OwDpcProcessPending();

    cur = s_CurrentThread;
    if (!cur) return;

    /* A blocked current thread must never be preempted through the
     * frame-capture path (its Context already holds a clean captured frame
     * from KeWaitForSingleObject, and overwriting it with the ISR frame of
     * an idle hlt would corrupt the resume point).  Instead, hand the CPU
     * to any ready thread directly. */
    if (cur->State != OW_THR_RUNNING) {
        next = ready_dequeue();
        if (next) {
            s_CurrentThread = next;
            next->State = OW_THR_RUNNING;
            next->Quantum = OW_PS_DEFAULT_QUANTUM;
            OwPsPrepResume(next);
#if defined(__aarch64__)
            ow_ps_aarch64_switch_as(next->ProcessId);
#endif
            ow_ps_resume_thread(&next->Context);
            /* Never returns. */
        }
        return;
    }

    if (cur->Quantum > 0) cur->Quantum--;

    if (cur->Quantum == 0) {
        next = ready_dequeue();
        if (next && next != cur) {
            /* Save the ISR frame into the outgoing thread's context. */
            OwPsFrameToContext(Frame, &cur->Context);
            cur->State = OW_THR_READY;
            ready_enqueue(cur);
            /* No console output here: this runs inside the PIT handler and
             * polled serial writes cost ~ms, which starves the ring. */

            s_CurrentThread = next;
            next->State = OW_THR_RUNNING;
            next->Quantum = OW_PS_DEFAULT_QUANTUM;
            OwPsPrepResume(next);
#if defined(__aarch64__)
            ow_ps_aarch64_switch_as(next->ProcessId);
#endif
            ow_ps_resume_thread(&next->Context);
            /* Never returns. */
        }
        if (next == cur) ready_enqueue(next);  /* invariant guard: put it back */
        /* No switch: reset quantum. */
        cur->Quantum = OW_PS_DEFAULT_QUANTUM;
    }
}

/* ====================================================================== */
/* OwPsThreadBootstrap - C entry for cold threads (called from asm)       */
/* ====================================================================== */
void OwPsThreadBootstrap(OW_THREAD_OBJECT* Thread) {
    typedef void (*entry_fn)(uint64_t);
    entry_fn fn;
    uint64_t arg;

    if (!Thread) {
        OwPsExitThread(1);
        return;
    }

    fn  = (entry_fn)Thread->EntryFunction;
    arg = Thread->EntryArg;

    ow_kprintf("[PSB] tid=%u\r\n", (unsigned)Thread->Tid);
    ow_kprintf("[PS] thread %u: entering user function 0x%llX\r\n",
               (unsigned)Thread->Tid, (unsigned long long)Thread->EntryFunction);

    if (fn) {
        fn(arg);
    }

    /* Thread function returned (or was NULL): exit cleanly. */
    OwPsExitThread(0);
    /* OwPsExitThread never returns (or halts if last thread). */
}

/* ====================================================================== */
/* OwPsScheduleNext - block current thread (context already captured),    */
/* run the next ready thread.                                             */
/* ====================================================================== */
void OwPsScheduleNext(void) {
    OW_THREAD_OBJECT* next;

    /* The caller (KeWaitForSingleObject / OW_SYS_PS_SLEEP) has already set
     * s_CurrentThread->State = OW_THR_BLOCKED and captured its context, so
     * it must NOT be re-enqueued into the ready queue. */
    next = ready_dequeue();
    if (next) {
        s_CurrentThread = next;
        next->State = OW_THR_RUNNING;
        next->Quantum = OW_PS_DEFAULT_QUANTUM;
        OwPsPrepResume(next);
#if defined(__aarch64__)
        ow_ps_aarch64_switch_as(next->ProcessId);
#endif
        ow_ps_resume_thread(&next->Context);
        /* Never returns. */
    }

    /* No ready threads: idle until a timer fires and wakes someone. A tick
     * will then take the "current thread not RUNNING" path above and switch
     * straight to the freshly-woken thread. */
#ifndef OW_HOST_HAL
    for (;;) {
#if defined(__aarch64__)
        __asm__ volatile("msr daifclr, #2"); /* unmask IRQ */
        __asm__ volatile("wfi");
#else
        __asm__ volatile("sti; hlt");
#endif
    }
#else
    for (;;) { }
#endif
}

/* ====================================================================== */
/* OwPsWakeThread - mark a thread ready and enqueue it.                   */
/* ====================================================================== */
void OwPsWakeThread(OW_THREAD_OBJECT* Thr) {
    if (!Thr) return;
    if (Thr->State == OW_THR_READY || Thr->State == OW_THR_RUNNING) return;
    Thr->State = OW_THR_READY;
    ready_enqueue(Thr);
}

/* ====================================================================== */
/* OwPsAbandonThread - retire a prepared-but-undispatched thread           */
/* ====================================================================== */
/* Used by the KDB executor when an instance is abandoned before its bound
 * thread ever resumed.  A thread that is still in the ready queue must leave it
 * before being marked terminated, or the scheduler would hand the CPU to a dead
 * thread.  A thread that is already running (current or preempted) is left to
 * the owning exit path. */
void OwPsAbandonThread(uint32_t ThreadId, uint32_t ProcessId) {
    uint32_t i;

    for (i = 0U; i < OW_PS_MAX_THREADS; ++i) {
        OW_THREAD_OBJECT* T = &s_Threads[i];
        if (T->Tid != ThreadId || T->ProcessId != ProcessId) continue;
        if (T->State == OW_THR_READY) {
            /* Unlink from the ready list (intrusive singly-linked head/tail). */
            OW_THREAD_OBJECT** slot = &s_ReadyHead;
            while (*slot && *slot != T) slot = &(*slot)->NextReady;
            if (*slot) {
                *slot = T->NextReady;
                if (!*slot) s_ReadyTail = (void*)0;
            }
        }
        T->State = OW_THR_TERMINATED;
        return;
    }
}

/* ====================================================================== */
/* Accessors                                                               */
/* ====================================================================== */
OW_THREAD_OBJECT* OwPsGetCurrentThread(void) { return s_CurrentThread; }
OW_THREAD_OBJECT* OwPsGetThreadByIndex(uint32_t Index) {
    if (Index >= OW_PS_MAX_THREADS) return (void*)0;
    return &s_Threads[Index];
}
OW_PROCESS_OBJECT* OwPsGetProcessById(uint32_t ProcessId) {
    uint32_t i;
    for (i = 0; i < OW_PS_MAX_PROCESSES; i++) {
        if (s_Procs[i].ProcessId == ProcessId) return &s_Procs[i];
    }
    return (OW_PROCESS_OBJECT*)0;
}
uint32_t OwPsGetProcessCount(void) {
    uint32_t i, n = 0;
    for (i = 0; i < OW_PS_MAX_PROCESSES; i++) {
        if (s_Procs[i].State == OW_PS_PROC_RUNNING || s_Procs[i].State == OW_PS_PROC_CREATED || s_Procs[i].Name[0] != '\0' || s_Procs[i].ProcessId != 0) n++;
    }
    return n;
}
OW_PROCESS_OBJECT* OwPsGetProcessByIndex(uint32_t Index) {
    uint32_t i, n = 0;
    for (i = 0; i < OW_PS_MAX_PROCESSES; i++) {
        if (s_Procs[i].State == OW_PS_PROC_RUNNING || s_Procs[i].State == OW_PS_PROC_CREATED || s_Procs[i].Name[0] != '\0' || s_Procs[i].ProcessId != 0) {
            if (n == Index) return &s_Procs[i];
            n++;
        }
    }
    return (OW_PROCESS_OBJECT*)0;
}
OW_PROCESS_OBJECT* OwPsFindProcessByName(const char* Name) {
    uint32_t i;
    if (!Name) return (OW_PROCESS_OBJECT*)0;
    for (i = 0; i < OW_PS_MAX_PROCESSES; i++) {
        const char *a = s_Procs[i].Name; const char *b = Name;
        while (*a && *b && *a == *b) { a++; b++; }
        if (*a == '\0' && *b == '\0' && s_Procs[i].Name[0] != '\0') return &s_Procs[i];
    }
    return (OW_PROCESS_OBJECT*)0;
}
OW_STATUS OwPsTerminateProcessById(uint32_t ProcessId, uint64_t ExitStatus) {
    OW_PROCESS_OBJECT *p = OwPsGetProcessById(ProcessId);
    if (!p) return (OW_STATUS)OW_ERR_NOT_FOUND;
    if (p->State == OW_PS_PROC_TERMINATED) return OW_SUCCESS;
    p->ExitStatus = ExitStatus;
    p->State = OW_PS_PROC_TERMINATED;
    return OW_SUCCESS;
}
OW_STATUS OwPsSignalProcess(uint32_t ProcessId, uint32_t Signal) {
    OW_PROCESS_OBJECT *p = OwPsGetProcessById(ProcessId);
    if (!p) return (OW_STATUS)OW_ERR_NOT_FOUND;
    /* Minimal signal model: 0=probe, 15=terminate, 9=kill */
    if (Signal == 0) return OW_SUCCESS;
    if (Signal == 9 || Signal == 15) return OwPsTerminateProcessById(ProcessId, (uint64_t)Signal);
    return (OW_STATUS)0xC0000002; /* not supported */
}
uint32_t OwPsGetTickCount(void) { return s_TickCount; }
