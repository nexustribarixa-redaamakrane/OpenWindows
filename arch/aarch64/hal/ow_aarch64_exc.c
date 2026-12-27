/* ow_aarch64_exc.c - AArch64 ("Arch64") exception + syscall dispatch (C side).
 *
 * Pairs with hal/interrupts_aarch64.S.  Real dispatch; nothing faked.
 */
#include <stdint.h>

#include "ow_types.h"
#include "asm/ow_aarch64_frame.h"

/* GIC dispatch from htl_aarch64.c. */
void ow_aarch64_irq_dispatch(void);

/* Syscall dispatcher (shared syscall/dispatcher.c on AArch64, or provided). */
int64_t OwSyscallDispatch(uint32_t SyscallId, uint64_t P1, uint64_t P2, uint64_t P3);

/* Shared page-fault handler (core/pgfault.c).  Frame is arch-opaque there. */
bool OwPfDispatch(void *Frame);

/* AArch64 page-fault / instruction-abort -> shared memory-management path
 * (core/pgfault.c OwPfDispatch).  Was a no-op stub; now real.  Returns nothing
 * here; if OwPfDispatch can't resolve, control returns (caller decides). */
extern void OwHalUartWriteString(const char *s);
static void a64_exc_hex(const char *label, uint64_t v) {
    static const char hx[] = "0123456789abcdef";
    char buf[20]; int i;
    OwHalUartWriteString(label);
    for (i = 15; i >= 0; i--) { buf[15 - i] = hx[(v >> (i * 4)) & 0xFULL]; }
    buf[16] = '\r'; buf[17] = '\n'; buf[18] = 0;
    OwHalUartWriteString(buf);
}

static volatile uint32_t g_a64_fault_log_count;
#define A64_FAULT_LOG_MAX 4u

static void a64_exc_halt(const char *reason) {
    OwHalUartWriteString("[A64-EXC] HALT: ");
    OwHalUartWriteString(reason);
    OwHalUartWriteString("\r\n");
    __asm__ volatile("msr daifset,#0xf" ::: "memory");
    for (;;) { __asm__ volatile("wfi"); }
}

/* Minimal AArch64 demand-fault resolver. Reuses shared VAD/run logic. */
extern int OwPfTryResolve(void *Frame, uint64_t FaultAddr, uint32_t Err);
/* OW_PF_RESOLVED == 0 in ow_pgfault.h */
#define A64_PF_RESOLVED 0

void ow_aarch64_page_fault(ow_aarch64_frame_t *f, uint64_t far, uint64_t esr) {
    /* Try to resolve user faults (demand paging / stack growth within VAD).
     * OwPfTryResolve is frame-agnostic (ignores Frame/Err) and checks the
     * current thread/process VAD + mapping itself. */
    int a64_pf_kind = -1;
    if (f && ((f->spsr_el1 & 0xFu) == 0u)) {
        /* EL0 fault: attempt demand resolve. */
        a64_pf_kind = OwPfTryResolve((void*)f, far, 0u);
        if (a64_pf_kind == A64_PF_RESOLVED) {
            return; /* retry faulting instruction */
        }
        /* unresolved EL0 fault: fall through to bounded diagnostic */
    }

    {
        uint32_t n = g_a64_fault_log_count;
        if (n < A64_FAULT_LOG_MAX) {
            g_a64_fault_log_count = n + 1;
            OwHalUartWriteString("[A64-EXC] page fault\r\n");
            a64_exc_hex("[A64-EXC] FAR=", far);
            a64_exc_hex("[A64-EXC] ESR=", esr);
            if (f) {
                uint64_t sp_el0 = 0;
                __asm__ volatile("mrs %0, sp_el0" : "=r"(sp_el0));
                a64_exc_hex("[A64-EXC] ELR=", f->elr_el1);
                a64_exc_hex("[A64-EXC] SPSR=", f->spsr_el1);
                a64_exc_hex("[A64-EXC] SP_EL1=", f->sp);
                a64_exc_hex("[A64-EXC] SP_EL0=", sp_el0);
            }
            {
                uint64_t ttbr0=0, ttbr1=0;
                extern void ow_mmu_debug_dump_pte(uint64_t root_phys, uint64_t va);
                __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr0));
                __asm__ volatile("mrs %0, ttbr1_el1" : "=r"(ttbr1));
                a64_exc_hex("[A64-EXC] TTBR0=", ttbr0);
                a64_exc_hex("[A64-EXC] TTBR1=", ttbr1);
                if (a64_pf_kind >= 0) a64_exc_hex("[A64-EXC] PF_KIND=", (uint64_t)(uint32_t)a64_pf_kind);
                if (f) {
                    a64_exc_hex("[A64-EXC] X0=", f->x[0]);
                    a64_exc_hex("[A64-EXC] X1=", f->x[1]);
                    a64_exc_hex("[A64-EXC] X2=", f->x[2]);
                    a64_exc_hex("[A64-EXC] X8=", f->x[8]);
                    a64_exc_hex("[A64-EXC] X30=", f->x[30]);
                    if (f->elr_el1 >= 0x40000000ULL && f->elr_el1 < 0x50000000ULL) {
                        volatile uint32_t *ip = (volatile uint32_t *)(uintptr_t)f->elr_el1;
                        a64_exc_hex("[A64-EXC] INS0=", (uint64_t)ip[0]);
                    }
                }
                ow_mmu_debug_dump_pte(ttbr0, far);
            }
        }
    }
    /* Unresolved EL0 user fault: terminate current thread; bounded halt fallback. */
    if (f && ((f->spsr_el1 & 0xFu) == 0u)) {
        extern void OwPsExitThread(uint64_t ExitCode);
        OwPsExitThread((uint64_t)0xA64F0001ULL);
    }
    a64_exc_halt("unhandled page/instruction fault");
}

/* Unknown synchronous exception: bounded diagnostic + controlled halt.
 * Returning would eret to same ELR and flood. */
void ow_aarch64_unknown_sync(ow_aarch64_frame_t *f) {
    uint32_t n = g_a64_fault_log_count;
    if (n < A64_FAULT_LOG_MAX) {
        g_a64_fault_log_count = n + 1;
        OwHalUartWriteString("[A64-EXC] unknown sync exception\r\n");
        if (f) {
            uint64_t sp_el0=0; __asm__ volatile("mrs %0, sp_el0":"=r"(sp_el0));
            a64_exc_hex("[A64-EXC] ESR=", f->esr_el1);
            a64_exc_hex("[A64-EXC] ELR=", f->elr_el1);
            a64_exc_hex("[A64-EXC] FAR=", f->far_el1);
            a64_exc_hex("[A64-EXC] SPSR=", f->spsr_el1);
            a64_exc_hex("[A64-EXC] SP_EL0=", sp_el0);
            a64_exc_hex("[A64-EXC] X0=", f->x[0]);
            a64_exc_hex("[A64-EXC] X1=", f->x[1]);
            a64_exc_hex("[A64-EXC] X30=", f->x[30]);
        }
    }
    a64_exc_halt("unhandled sync exception");
}

/* SVC syscall on AArch64.
 * ABI (AArch64 bring-up): x8 = syscall id, x0-x2 = args, return in x0.
 * Mirrors shared OwSyscallDispatch(id,p1,p2,p3) contract. */
void ow_aarch64_svc(ow_aarch64_frame_t *f) {
    uint32_t id = (uint32_t)(f->x[8] & 0xFFFFFFFFu);
    uint64_t p1 = f->x[0];
    uint64_t p2 = f->x[1];
    uint64_t p3 = f->x[2];
    uint64_t elr_before = f->elr_el1;
    uint64_t spsr_before = f->spsr_el1;
    uint64_t sp_before = f->sp;
    uint64_t lr_before = f->x[30];
    int64_t r = OwSyscallDispatch(id, p1, p2, p3);
    if (f->elr_el1 != elr_before || f->spsr_el1 != spsr_before || f->sp != sp_before || f->x[30] != lr_before) {
        OwHalUartWriteString("[A64-SVC] frame corrupted by syscall id=");
        { char b[12]; int i=0; uint32_t v=id; if(!v){b[i++]='0';} else { char t[12]; int n=0; while(v){t[n++]='0'+(char)(v%10); v/=10;} while(n--) b[i++]=t[n]; } b[i]=0; OwHalUartWriteString(b); }
        OwHalUartWriteString("\r\n");
        a64_exc_hex("[A64-SVC] elr before=", elr_before);
        a64_exc_hex("[A64-SVC] elr after =", f->elr_el1);
        a64_exc_hex("[A64-SVC] lr  before=", lr_before);
        a64_exc_hex("[A64-SVC] lr  after =", f->x[30]);
        a64_exc_hex("[A64-SVC] sp  before=", sp_before);
        a64_exc_hex("[A64-SVC] sp  after =", f->sp);
        /* Restore only corrupted fields; do not clobber scheduler-owned frame state. */
        f->spsr_el1 = spsr_before;
        f->sp = sp_before;
        f->x[30] = lr_before;
        f->elr_el1 = elr_before;
    }
    f->x[0] = (uint64_t)r;
    /* Skip the svc instruction on return. */
    f->elr_el1 += 4u;
}

/* Synchronous exception. */
void ow_aarch64_sync_handler(ow_aarch64_frame_t *f) {
    uint64_t ec = (f->esr_el1 >> OW_AARCH64_ESR_EC_SHIFT) & OW_AARCH64_ESR_EC_MASK;
    switch (ec) {
    case OW_AARCH64_EC_SVC64:
        ow_aarch64_svc(f);
        break;
    case OW_AARCH64_EC_DABT_LOW:
    case OW_AARCH64_EC_DABT_SAME:
    case OW_AARCH64_EC_IABT_LOW:
    case OW_AARCH64_EC_IABT_SAME:
        ow_aarch64_page_fault(f, f->far_el1, f->esr_el1);
        break;
    default:
        ow_aarch64_unknown_sync(f);
        break;
    }
}

/* Scheduler tick (ps/ps.c). On AArch64 the ISR frame is ow_aarch64_frame_t;
 * the AArch64 build of ps.c consumes it (see OwPsFrameToContext). */
void OwPsSchedulerTick(void *Frame);
/* Set/cleared by the timer IRQ handler (htl_aarch64.c) around dispatch. */
extern volatile uint32_t g_aarch64_timer_tick_pending;

/* IRQ vector -> GIC dispatch.  EOI is issued inside ow_aarch64_irq_dispatch()
 * before we may switch threads (the scheduler may not return). */
void ow_aarch64_irq_dispatch_frame(ow_aarch64_frame_t *f) {
    ow_aarch64_irq_dispatch();
    if (g_aarch64_timer_tick_pending) {
        g_aarch64_timer_tick_pending = 0;
        OwPsSchedulerTick((void *)f);
    }
}

/* FIQ: on QEMU virt GICv2 both IRQ+FIQ feed the same dispatcher; real. */
void ow_aarch64_fiq(ow_aarch64_frame_t *f) { (void)f; ow_aarch64_irq_dispatch(); }
/* SError (async external abort): mask + halt; not silently ignored. */
__attribute__((noreturn)) void ow_aarch64_serror(ow_aarch64_frame_t *f) { (void)f; __asm__ volatile("msr daifset,#0xf"); for(;;){__asm__ volatile("wfi");} }
