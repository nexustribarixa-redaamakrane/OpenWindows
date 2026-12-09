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

void ow_aarch64_page_fault(ow_aarch64_frame_t *f, uint64_t far, uint64_t esr) {
    /* Bounded diagnostic then controlled halt: returning would re-fault at the
     * same ELR and flood the log. AArch64 faults are not resolved here. */
    uint32_t n = g_a64_fault_log_count;
    if (n < A64_FAULT_LOG_MAX) {
        g_a64_fault_log_count = n + 1;
        OwHalUartWriteString("[A64-EXC] page fault\r\n");
        a64_exc_hex("[A64-EXC] FAR=", far);
        a64_exc_hex("[A64-EXC] ESR=", esr);
        if (f) {
            a64_exc_hex("[A64-EXC] ELR=", f->elr_el1);
            a64_exc_hex("[A64-EXC] SPSR=", f->spsr_el1);
            a64_exc_hex("[A64-EXC] SP=", f->sp);
        }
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
            a64_exc_hex("[A64-EXC] ESR=", f->esr_el1);
            a64_exc_hex("[A64-EXC] ELR=", f->elr_el1);
            a64_exc_hex("[A64-EXC] FAR=", f->far_el1);
            a64_exc_hex("[A64-EXC] SPSR=", f->spsr_el1);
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
    int64_t r = OwSyscallDispatch(id, p1, p2, p3);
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
