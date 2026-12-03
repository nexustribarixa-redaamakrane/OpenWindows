/* ow_arch64_main.c - AArch64 ("Arch64") kernel entry + boot self-test.
 *
 * Called from arch/aarch64/boot/boot_aarch64.S after BSS is cleared and a
 * stack is established.  Prints a banner on the PL011 console, installs the
 * exception vector table, brings up the shared (architecture-neutral) IRQL and
 * KIRQL engines through the AArch64 interrupt backend, runs a self-test, and
 * powers off via PSCI.
 *
 * This is the minimal *bootable* Arch64 slice.  The full x86-64 kernel
 * (paging, GIC/PIC, MMIO drivers, context switching, syscalls, OWX loading)
 * is NOT yet ported - see arch/aarch64/README.md.  Nothing here fabricates
 * unported hardware behaviour; every printed PASS corresponds to code that
 * actually ran on the AArch64 target.
 */
#include <stdint.h>
#include <stdbool.h>

#include "ow_types.h"
#include "ow_arch.h"
#include "ow_irql.h"
#include "ow_kirql.h"
#include "ow_kprintf.h"
#include "ow_io.h"

/* UART (arch/aarch64/kernel/ow_uart_aarch64.c). */
void ow_uart_init(void);

/* Exception table (arch/aarch64/boot/vectors_aarch64.S). */
extern char ow_aarch64_vectors[];

static int g_checks_run = 0;
static int g_checks_failed = 0;

static void check(const char *name, bool ok) {
    g_checks_run++;
    if (!ok) g_checks_failed++;
    ow_kprintf("  [%s] %s\n", ok ? "PASS" : "FAIL", name);
}

/* Install VBAR_EL1. */
static void ow_aarch64_install_vectors(void) {
    __asm__ volatile ("msr vbar_el1, %0; isb" : : "r"(ow_aarch64_vectors) : "memory");
}

/* PSCI SYSTEM_OFF (0x84000008) via hvc; QEMU virt honours it.  Does not return. */
static void ow_arch64_psci_system_off(void) {
    register uint64_t x0 __asm__("x0") = 0x84000008ull;
    __asm__ volatile ("hvc #0" : : "r"(x0) : "memory");
    for (;;) { __asm__ volatile ("wfi"); }   /* not reached */
}

/* Trap handler for vectors_aarch64.S.  Currently a reporter; it does not
 * return.  A full AArch64 trap frame + IRQ dispatch is a documented TODO. */
void ow_aarch64_trap(uint64_t vector) {
    uint64_t esr = 0, far = 0, elr = 0;
    __asm__ volatile ("mrs %0, esr_el1" : "=r"(esr));
    __asm__ volatile ("mrs %0, far_el1" : "=r"(far));
    __asm__ volatile ("mrs %0, elr_el1" : "=r"(elr));
    ow_kprintf("\n[AArch64 TRAP] vector=%u ESR_EL1=0x%x FAR_EL1=0x%x ELR_EL1=0x%x\n",
               (unsigned)vector, (unsigned)esr, (unsigned)far, (unsigned)elr);
    for (;;) { __asm__ volatile ("wfi"); }
}

void ow_arch64_main(void) {
    OW_STATUS st;
    IRQL_STATE saved_irql;
    KIRQL_STATE saved_kirql;
    bool masked_before, masked_during, masked_after;
    bool saved_if;

    ow_uart_init();
    ow_aarch64_install_vectors();

    ow_kprintf("\n");
    ow_kprintf("OpenWindows kernel - AArch64 (Arch64) edition\n");
    ow_kprintf("freestanding ARM64 port; shared IRQL/KIRQL on AArch64 backend\n");
    ow_kprintf("Architecture backend id = %u (OW_ARCH_AARCH64)\n\n", (unsigned)OW_ARCH_AARCH64);

    /* ---- shared architecture-neutral engines on the AArch64 backend ---- */
    st = OwIrqlBackendInit(OW_ARCH_AARCH64);
    check("OwIrqlBackendInit(OW_ARCH_AARCH64)", ow_status_success(st));
    check("OwArchBackendSupported(OW_ARCH_AARCH64)", OwArchBackendSupported(OW_ARCH_AARCH64));

    st = OwIrqlInitialize();
    check("OwIrqlInitialize()", ow_status_success(st));
    st = OwKirqlInitialize();
    check("OwKirqlInitialize()", ow_status_success(st));

    /* ---- IRQL domain on AArch64 ---- */
    check("IRQL starts at minimum", KeGetCurrentIrql() == IRQL_MINIMUM);
    st = KeRaiseIrql(IRQL_NO_BLOCK, &saved_irql);
    check("KeRaiseIrql(IRQL_NO_BLOCK)", ow_status_success(st) && KeGetCurrentIrql() == IRQL_NO_BLOCK);
    st = KeLowerIrql(&saved_irql);
    check("KeLowerIrql()", ow_status_success(st) && KeGetCurrentIrql() == IRQL_MINIMUM);

    /* ---- logical mask translation on the AArch64 backend ---- */
    check("backend SetIrql(IRQL_NO_BLOCK)", OwIrqBackendAarch64SetIrql((uint64_t)IRQL_NO_BLOCK));
    check("backend GetIrql == IRQL_NO_BLOCK", OwIrqBackendAarch64GetIrql() == (uint64_t)IRQL_NO_BLOCK);
    check("backend refuses above-domain level", !OwIrqBackendAarch64SetIrql((uint64_t)((int64_t)IRQL_MAXIMUM + 1)));

    /* ---- KIRQL independent virtual domain on AArch64 ---- */
    check("KIRQL starts at minimum", KeGetCurrentKIrql() == KIRQL_MINIMUM);
    st = KeRaiseKIrql(KIRQL_NO_BLOCK, &saved_kirql);
    check("KeRaiseKIrql(KIRQL_NO_BLOCK)", ow_status_success(st) && KeGetCurrentKIrql() == KIRQL_NO_BLOCK);
    check("KIRQL raise did not change host IRQL", KeGetCurrentIrql() == IRQL_MINIMUM);
    st = KeLowerKIrql(&saved_kirql);
    check("KeLowerKIrql()", ow_status_success(st) && KeGetCurrentKIrql() == KIRQL_MINIMUM);

    /* ---- real PSTATE.DAIF critical section ---- */
    ow_sti();                                   /* unmask IRQ to test save/restore */
    masked_before = OwIrqBackendAarch64IrqMasked();
    OwIrqBackendAarch64LockIrq();               /* msr daifset,#2 */
    masked_during = OwIrqBackendAarch64IrqMasked();
    OwIrqBackendAarch64UnlockIrq();             /* restore saved DAIF */
    masked_after = OwIrqBackendAarch64IrqMasked();
    check("DAIF.I clear before lock", !masked_before);
    check("DAIF.I set during lock", masked_during);
    check("DAIF.I restored after unlock", masked_after == masked_before);

    /* ---- shared ow_io.h per-ISA interrupt masking ---- */
    ow_cli();
    check("ow_cli masks IRQ (DAIF.I)", OwIrqBackendAarch64IrqMasked());
    ow_sti();
    check("ow_sti unmasks IRQ (DAIF.I)", !OwIrqBackendAarch64IrqMasked());
    saved_if = OwIrqBackendAarch64IrqMasked();
    {
        uint64_t f = ow_irq_save();
        bool during = OwIrqBackendAarch64IrqMasked();
        ow_irq_restore(f);
        check("ow_irq_save masks IRQ", during);
        check("ow_irq_restore restores DAIF", OwIrqBackendAarch64IrqMasked() == saved_if);
    }

    ow_kprintf("\nOW_ARCH64 self-test: %d run, %d failed\n", g_checks_run, g_checks_failed);
    ow_kprintf("%s\n", g_checks_failed == 0 ? "OW_ARCH64_READY" : "OW_ARCH64_FAILED");

    ow_arch64_psci_system_off();
}
