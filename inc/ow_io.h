/* ow_io.h - Port I/O + interrupt masking, multi-ISA (Linux arch/ approach).
 *
 * One common header; per-instruction-set behaviour is selected at compile time
 * exactly like Linux picks arch/<isa>/include/asm/io.h + asm-generic fallbacks:
 *
 *   - OW_IO_ARCH_X86_64  : x86-64.  Real `in`/`out` port I/O; interrupt masking
 *                          via RFLAGS.IF (`cli`/`sti`, `pushfq`, `pop`).
 *   - OW_IO_ARCH_AARCH64 : AArch64 ("Arch64").  No port I/O exists; port-I/O
 *                          helpers are explicit no-ops (drivers must use MMIO).
 *                          Interrupt masking uses PSTATE.DAIF.I
 *                          (`mrs daif`, `msr daifset/daifclr/daif`, `#2` = IRQ).
 *   - OW_IO_ARCH_HOST    : OW_HOST_HAL host test harness.  No real hardware;
 *                          interrupt masking is a no-op; port I/O on a host
 *                          x86-64 still emits instructions but is never used.
 *
 * Freestanding: no libc.
 */
#ifndef OW_IO_H
#define OW_IO_H

#include <stdint.h>

/* ---- ISA selection ------------------------------------------------------- */
#if defined(OW_HOST_HAL)
    #define OW_IO_ARCH_HOST    1
#elif defined(__aarch64__)
    #define OW_IO_ARCH_AARCH64 1
#else
    #define OW_IO_ARCH_X86_64  1
#endif

/* ===================================================================== */
/* Port I/O                                                              */
/* ===================================================================== */
#if defined(OW_IO_ARCH_AARCH64)

/* AArch64 has no x86-style I/O ports.  These are explicit no-ops so shared
 * code still links; a real AArch64 driver layer must use memory-mapped I/O
 * (MMIO) instead.  They never touch hardware. */
static inline uint8_t  ow_inb(uint16_t port)  { (void)port; return 0; }
static inline void     ow_outb(uint16_t port, uint8_t value)  { (void)port; (void)value; }
static inline uint16_t ow_inw(uint16_t port)  { (void)port; return 0; }
static inline void     ow_outw(uint16_t port, uint16_t value) { (void)port; (void)value; }

#else /* x86-64 or host */

static inline uint8_t ow_inb(uint16_t port) {
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void ow_outb(uint16_t port, uint8_t value) {
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint16_t ow_inw(uint16_t port) {
    uint16_t value;
    __asm__ volatile ("inw %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void ow_outw(uint16_t port, uint16_t value) {
    __asm__ volatile ("outw %0, %1" : : "a"(value), "Nd"(port));
}

#endif

/* ===================================================================== */
/* Interrupt masking                                                     */
/* ===================================================================== */
#if defined(OW_IO_ARCH_HOST)

/* Host harness: no real interrupts to mask. */
static inline void ow_cli(void) { }
static inline void ow_sti(void) { }
static inline uint64_t ow_irq_save(void) { return 0; }
static inline void ow_irq_restore(uint64_t flags) { (void)flags; }

#elif defined(OW_IO_ARCH_AARCH64)

/* AArch64 PSTATE.DAIF.I critical section.  DAIF immediate bit1 == I (IRQ). */
static inline void ow_cli(void) {
    __asm__ volatile ("msr daifset, #2" : : : "memory");
}

static inline void ow_sti(void) {
    __asm__ volatile ("msr daifclr, #2" : : : "memory");
}

/* Save PSTATE.DAIF, disable IRQ, restore later.  Bit7 of DAIF == I (masked). */
static inline uint64_t ow_irq_save(void) {
    uint64_t daif;
    __asm__ volatile ("mrs %0, daif" : "=r"(daif) : : "memory");
    __asm__ volatile ("msr daifset, #2" : : : "memory");
    return daif;
}

static inline void ow_irq_restore(uint64_t flags) {
    __asm__ volatile ("msr daif, %0" : : "r"(flags) : "memory");
}

#else /* x86-64 */

static inline void ow_cli(void) {
    __asm__ volatile ("cli");
}

static inline void ow_sti(void) {
    __asm__ volatile ("sti");
}

/* IF-preserving cli/sti pair: save RFLAGS (including IF), disable
 * interrupts, and restore the original IF state later.  This avoids
 * enabling interrupts that were already off — critical during boot
 * before PIC remapping where IRQ0 collides with vector 8 (#DF).    */
static inline uint64_t ow_irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static inline void ow_irq_restore(uint64_t flags) {
    if (flags & 0x200u)
        __asm__ volatile ("sti" : : : "memory");
}

#endif

/* ===================================================================== */
/* Misc                                                                  */
/* ===================================================================== */
static inline void ow_io_wait(void) {
#if defined(OW_IO_ARCH_AARCH64)
    /* No port-0x80 delay port on AArch64; a couple of no-ops suffice. */
    __asm__ volatile ("nop; nop");
#else
    ow_outb(0x80, 0x00);
#endif
}

static inline void ow_hlt_loop(void) {
#if defined(OW_IO_ARCH_HOST)
    for (;;) { }
#elif defined(OW_IO_ARCH_AARCH64)
    while (1) {
        __asm__ volatile ("msr daifset, #2" : : : "memory"); /* mask IRQ */
        __asm__ volatile ("wfi" : : : "memory");             /* wait for interrupt */
    }
#else
    while (1) {
        __asm__ volatile ("cli; hlt");
    }
#endif
}

static inline void ow_poweroff(void) {
#if defined(OW_IO_ARCH_AARCH64)
    /* No port-I/O poweroff; halt.  (PSCI SYSTEM_OFF would go here on hardware.) */
    ow_hlt_loop();
#else
    ow_outw(0x604, 0x2000);
    ow_outw(0xB004, 0x2000);
    ow_outw(0x600, 0x34);
    ow_hlt_loop();
#endif
}

#endif /* OW_IO_H */
