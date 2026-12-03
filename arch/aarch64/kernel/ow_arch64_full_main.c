/* ow_arch64_full_main.c - AArch64 ("Arch64") FULL-kernel boot entry.
 *
 * Real boot integration (NOT a minimal test): 
 *   early env -> identity map + enable MMU -> HAL (PL011/GICv2/generic timer)
 *   -> install exception vectors (VBAR_EL1) -> start scheduler tick -> ... .
 *
 * Goal is to call the shared `void _start(void)` (core/main.c).  See the
 * honest status in arch/aarch64/README.md for what is wired vs. pending.
 */
#include <stdint.h>

#include "ow_types.h"
#include "ow_hal.h"

/* arch/aarch64/mm/mmu_aarch64.c */
int  ow_mmu_init_identity(uint64_t num_gib);
int  ow_mmu_enabled(void);
uint64_t ow_mmu_read_root(void);

/* arch/aarch64/hal */
extern char ow_aarch64_vectors[];   /* hal/interrupts_aarch64.S */
void OwHalGicInit(void);
int  OwHalTimerInit(uint32_t hz);

/* Shared kernel entry (core/main.c). */
void OwKernelMain(void);

static void install_vectors(void) {
    __asm__ volatile ("msr vbar_el1, %0; isb" : : "r"(ow_aarch64_vectors) : "memory");
}

static void irq_unmask(void) { __asm__ volatile ("msr daifclr, #2" : : : "memory"); }

void ow_arch64_full_main(void) {
    /* 1. early serial before anything else. */
    OwHalUartInitialize();
    OwHalUartWriteString("\nOpenWindows AArch64 (Arch64) FULL boot\n");

    /* 2. identity map + enable MMU. */
    OwHalUartWriteString("[mmu] building identity map...\n");
    ow_mmu_init_identity(4 /* GiB */);
    if (ow_mmu_enabled()) {
        OwHalUartWriteString("[mmu] MMU ON, identity map active\n");
    } else {
        OwHalUartWriteString("[mmu] WARNING: MMU not enabled!\n");
    }

    /* 3. HAL: PL011 + GICv2. */
    OwHalInitialize();
    OwHalUartWriteString("[hal] PL011 + GICv2 online\n");

    /* 4. exception vectors. */
    install_vectors();
    OwHalUartWriteString("[hal] VBAR_EL1 installed\n");

    /* 5. generic timer @1000 Hz + unmask IRQ. */
    OwHalTimerInit(1000);
    irq_unmask();
    OwHalUartWriteString("[timer] CNTP 1000 Hz, IRQ unmasked\n");

    /* 6. transfer to shared kernel. */
    OwHalUartWriteString("[boot] -> OwKernelMain (shared OpenWindows kernel)\n");
    OwKernelMain();

    /* not reached */
    for (;;) { __asm__ volatile ("wfi"); }
}
