/* ow_mmu.h - per-ISA MMU hooks, Linux arch/<isa>/include/asm/pgtable.h style.
 *
 * The x86-64 kernel historically used raw `mov cr3`, `invlpg`, `mov cr2`
 * inline asm.  These helpers expose the SAME operations per ISA so shared
 * memory management code compiles on every architecture:
 *
 *   - OW_HOST_HAL      : host test harness; no real page tables.  No-ops /
 *                        returns 0 (callers already guard hardware paths).
 *   - __aarch64__      : AArch64 ("Arch64").  TTBR0_EL1/TTBR1_EL1 root,
 *                        `tlbi` + `dsb sy; isb`, FAR_EL1 page-fault address.
 *                        NOTE: this only makes the shared code COMPILE and
 *                        LINK for AArch64; a full AArch64 MMU (MAIR/TCR
 *                        setup, page-table format) is not yet wired - see
 *                        arch/aarch64/mm.  No fabricated mappings.
 *   - default x86-64   : `movq %%cr3`, `movq %0,%%cr3`, `invlpg`, `movq %%cr2`.
 */
#ifndef OW_MMU_H
#define OW_MMU_H

#include <stdint.h>

#if defined(OW_HOST_HAL)

static inline uint64_t ow_mmu_read_root(void) { return 0; }
static inline void     ow_mmu_write_root(uint64_t root) { (void)root; }
static inline void     ow_mmu_invalidate(uint64_t va) { (void)va; }
static inline uint64_t ow_mmu_pf_addr(void) { return 0; }

#elif defined(__aarch64__)

static inline uint64_t ow_mmu_read_root(void) {
    uint64_t v;
    __asm__ volatile ("mrs %0, ttbr0_el1" : "=r"(v) : : "memory");
    return v;
}
static inline void ow_mmu_write_root(uint64_t root) {
    __asm__ volatile ("msr ttbr0_el1, %0" : : "r"(root) : "memory");
    __asm__ volatile ("dsb sy; isb" : : : "memory");
    __asm__ volatile ("tlbi vmalle1is" : : : "memory");
    __asm__ volatile ("dsb sy; isb" : : : "memory");
}
static inline void ow_mmu_invalidate(uint64_t va) {
    /* AArch64 `tlbi vaae1is` takes VA[55:12]. */
    __asm__ volatile ("tlbi vaae1is, %0" : : "r"(va >> 12) : "memory");
    __asm__ volatile ("dsb sy; isb" : : : "memory");
}
static inline uint64_t ow_mmu_pf_addr(void) {
    uint64_t v;
    __asm__ volatile ("mrs %0, far_el1" : "=r"(v) : : "memory");
    return v;
}

#else /* x86-64 */

static inline uint64_t ow_mmu_read_root(void) {
    uint64_t cr3;
    __asm__ volatile ("movq %%cr3, %0" : "=r"(cr3));
    return cr3;
}
static inline void ow_mmu_write_root(uint64_t root) {
    __asm__ volatile ("movq %0, %%cr3" : : "r"(root) : "memory");
}
static inline void ow_mmu_invalidate(uint64_t va) {
    __asm__ volatile ("invlpg (%0)" : : "r"(va) : "memory");
}
static inline uint64_t ow_mmu_pf_addr(void) {
    uint64_t cr2;
    __asm__ volatile ("movq %%cr2, %0" : "=r"(cr2));
    return cr2;
}

#endif

#endif /* OW_MMU_H */
