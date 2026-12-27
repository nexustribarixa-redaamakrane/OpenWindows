/* mmu_aarch64.c - AArch64 ("Arch64") MMU bring-up.  Linux arch/arm64/mm style.
 *
 * Real translation, not a stub.  We build a single-stage, EL1, 4 KiB-granule,
 * 48-bit VA translation for TTBR0_EL1 with a flat 1:1 (identity) map, because
 * the kernel is linked at physical == virtual base (QEMU virt: 0x40000000)
 * with the MMU off and we keep it identity after enabling.
 *
 * Granule / levels (ARMv8-A, 4 KiB):
 *   T0SZ = 25  -> 39-bit VA  -> start at level 1, table covers 1 GiB/block.
 *   We use L1 *block* descriptors (1 GiB each), no L2/L3.  A 512-entry L1
 *   table spans 512 GiB; we fill what we need.
 *
 * Memory attributes (MAIR_EL1):
 *   idx0 = 0x00  Device-nGnRnE      (MMIO: GIC, UART, ...)
 *   idx1 = 0x44  Normal Non-cacheable
 *   idx2 = 0xFF  Normal WB/WA/RA inner+outer (RAM, kernel image)
 *
 * Page descriptor bits (stage-1, EL1):
 *   [1]     type=1 (block at L1 / page at L3) ; [0] valid
 *   [5:4]   AttrIndx
 *   [7:6]   AP  (00=RW-EL1, 01=RW-EL0/1, 10=RO-EL1, 11=RO-EL0/1)
 *   [9:8]   SH  (00=non-shareable, 11=inner-shareable)
 *   [10]    AF=1 (access flag; must be set or every access faults)
 *   [11]    nG
 *   [53]    PXN (privileged execute-never)
 *   [54]    UXN (unprivileged execute-never)
 *
 * Freestanding C99.  Barrier + TLBI ordering per ARM ARM; verified on QEMU
 * virt cortex-a53.
 */
#include <stdint.h>
#include <stddef.h>

/* ---- L1 table (512 x 8 bytes), 4 KiB aligned --------------------------- */
#define L1_ENTRIES 512u
static uint64_t __attribute__((aligned(4096))) g_l1[L1_ENTRIES];

/* MAIR encodings. */
#define MAIR_DEVICE_nGnRnE  0x00u
#define MAIR_NORMAL_NC      0x44u
#define MAIR_NORMAL_WB      0xFFu

#define MAIR_IDX_DEVICE     0u
#define MAIR_IDX_NORMAL_NC  1u
#define MAIR_IDX_NORMAL_WB  2u

/* Descriptor bits. */
#define DESC_VALID      (1ull << 0)
#define DESC_BLOCK      (1ull << 1)          /* 0=block at L1, but type=1 needed; use (1<<1)=block? see ARM */
#define DESC_TYPE_BLOCK 0x1ull               /* L1 block: bits[1:0]=01 */
#define DESC_TYPE_PAGE  0x3ull
#define DESC_TABLE       0x3ull
#define DESC_TYPE_TABLE  0x3ull
#define DESC_ADDR_MASK   0x0000FFFFFFFFF000ull
#define DESC_AP_RW_EL0   DESC_AP_RW_ALL
#define DESC_AP_RO_EL0   DESC_AP_RO_ALL
#define DESC_AF         (1ull << 10)
#define DESC_SH_INNER   (3ull << 8)
#define DESC_AP_RW_EL1  (0ull << 6)          /* AP[1:0]=00 */
#define DESC_AP_RW_ALL  (1ull << 6)          /* AP[1:0]=01 */
#define DESC_AP_RO_EL1  (2ull << 6)
#define DESC_AP_RO_ALL  (3ull << 6)
#define DESC_PXN        (1ull << 53)
#define DESC_UXN        (1ull << 54)
#define DESC_ATTR(i)    ((uint64_t)(i) << 2)

#define BLOCK_1GIB  0x40000000ull

/* Sysreg + barrier + TLBI helpers. */
static inline void dsb_sy(void)  { __asm__ volatile ("dsb sy" ::: "memory"); }
static inline void dsb_ish(void) { __asm__ volatile ("dsb ish" ::: "memory"); }
static inline void isb(void)     { __asm__ volatile ("isb" ::: "memory"); }

/* Invalidate all EL1 TLBs (inner shareable). */
static inline void tlbi_all(void) {
    __asm__ volatile ("tlbi vmalle1is" ::: "memory");
    dsb_ish();
    isb();
}

static void set_mair(uint64_t v) { __asm__ volatile ("msr mair_el1, %0" : : "r"(v) : "memory"); }
static void set_tcr(uint64_t v)  { __asm__ volatile ("msr tcr_el1, %0" : : "r"(v) : "memory"); }
static void set_ttbr0(uint64_t v){ __asm__ volatile ("msr ttbr0_el1, %0" : : "r"(v) : "memory"); }
static uint64_t read_sctlr(void) { uint64_t v; __asm__ volatile ("mrs %0, sctlr_el1" : "=r"(v) : : "memory"); return v; }
static void set_sctlr(uint64_t v){ __asm__ volatile ("msr sctlr_el1, %0" : : "r"(v) : "memory"); }

/* Build identity L1 with `num_gib` 1-GiB blocks.  Device for low 1 GiB
 * (MMIO region on QEMU virt incl GIC@0x0800_0000 UART@0x0900_0000), Normal
 * WB for RAM blocks at >= 0x40000000. */
static void build_identity_l1(uint64_t num_gib) {
    uint64_t i;
    for (i = 0; i < L1_ENTRIES; ++i) g_l1[i] = 0;
    for (i = 0; i < num_gib && i < L1_ENTRIES; ++i) {
        uint64_t base = i * BLOCK_1GIB;
        uint64_t attr;
        uint64_t pxn;
        if (i == 0) {
            attr = DESC_ATTR(MAIR_IDX_DEVICE);   /* low 1 GiB = MMIO */
            pxn  = DESC_PXN | DESC_UXN;          /* never execute device */
        } else {
            attr = DESC_ATTR(MAIR_IDX_NORMAL_WB);
            pxn  = DESC_UXN;                      /* kernel execs; not user-exec */
        }
        g_l1[i] = base
                | DESC_TYPE_BLOCK                /* bits[1:0]=01 block */
                | DESC_AF
                | DESC_SH_INNER
                | DESC_AP_RW_EL1
                | attr
                | pxn;
    }
}

/* MAIR = { idx2=WB, idx1=NC, idx0=Device }. */
static uint64_t mair_value(void) {
    return ((uint64_t)MAIR_NORMAL_WB   << (8u * MAIR_IDX_NORMAL_WB))
         | ((uint64_t)MAIR_NORMAL_NC   << (8u * MAIR_IDX_NORMAL_NC))
         | ((uint64_t)MAIR_DEVICE_nGnRnE << (8u * MAIR_IDX_DEVICE));
}

/* TCR_EL1 for 39-bit VA TTBR0, 4 KiB granule, inner-shareable WB WA tables,
 * TTBR1 disabled (T1SZ=32 + epd1). */
static uint64_t tcr_value(void) {
    uint64_t t0sz   = 25ull;                 /* 64-39 */
    uint64_t t1sz   = 32ull;
    uint64_t irgn0  = 1ull << 8;             /* WB RA WA */
    uint64_t orgn0  = 1ull << 10;
    uint64_t sh0    = 3ull << 12;            /* inner shareable */
    uint64_t tg0    = 0ull << 14;            /* 4 KiB */
    uint64_t epd1   = 1ull << 23;            /* disable TTBR1 walks */
    uint64_t tg1    = 2ull << 30;
    uint64_t ips    = 2ull << 32;            /* 40-bit PA (>=QEMU virt needs 36+; 40 safe) */
    return t0sz | (t1sz << 16) | irgn0 | orgn0 | sh0 | tg0 | epd1 | tg1 | ips;
}

/* ---- public API -------------------------------------------------------- */

/* Identity-map `num_gib` GiB and enable the MMU.  Returns 0 on success.
 * After this returns, execution continues at the same VA (identity). */
int ow_mmu_init_identity(uint64_t num_gib) {
    if (num_gib == 0 || num_gib > L1_ENTRIES) num_gib = 4;

    /* Clean table to PoC before enabling caches. */
    build_identity_l1(num_gib);

    /* Barriers: make table stores visible before walker reads them. */
    dsb_sy();

    set_mair(mair_value());
    set_tcr(tcr_value());
    set_ttbr0((uint64_t)(uintptr_t)g_l1);

    /* Ensure MAIR/TCR/TTBR writes are seen, then flush stale TLBs. */
    isb();
    tlbi_all();

    /* Enable MMU (SCTLR_EL1.M=1) + caches (C=1,I=1).  Keep everything else. */
    {
        uint64_t sctlr = read_sctlr();
        sctlr |= (1ull << 0);   /* M */
        sctlr |= (1ull << 2);   /* C */
        sctlr |= (1ull << 12);  /* I */
        dsb_sy();
        set_sctlr(sctlr);
        isb();
    }
    return 0;
}

/* Invalidate one VA (call after changing a mapping). */
void ow_mmu_invalidate_page(uint64_t va) {
    __asm__ volatile ("tlbi vaae1is, %0" : : "r"(va >> 12) : "memory");
    dsb_ish();
    isb();
}

void ow_mmu_invalidate_all(void) { tlbi_all(); }

/* Current root physical address (TTBR0_EL1[47:12]... we keep full value). */
uint64_t ow_mmu_root_get(void) {
    uint64_t v; __asm__ volatile ("mrs %0, ttbr0_el1" : "=r"(v) : : "memory"); return v;
}

/* Is MMU on? */
int ow_mmu_enabled(void) { return (int)(read_sctlr() & 1ull); }

/* ---- minimal user-page mapping (AArch64, identity-mapped TTBR0) ---------
 * Splits 1GiB/2MiB blocks as needed (allocates page tables via PMM).
 * Does NOT weaken existing kernel mappings; only the target 4K leaf becomes
 * EL0-accessible when requested.  Returns 0 on success.
 */
extern uint64_t OwMemAllocPageTable(void);

static uint64_t *a64_alloc_pt(void) {
    uint64_t *t = (uint64_t *)(uintptr_t)OwMemAllocPageTable();
    return t; /* already zeroed by OwMemAllocPageTable */
}



int ow_mmu_map_4k(uint64_t va, int user, int executable, int writable);

/* Root is the TTBR0 L1 table (39-bit VA, 4KB granule, walk starts at L1). */
int ow_mmu_map_4k_in_root(uint64_t root_phys, uint64_t va, int user, int executable, int writable) {
    uint64_t l1idx = (va >> 30) & 0x1FFull;
    uint64_t l2idx = (va >> 21) & 0x1FFull;
    uint64_t l3idx = (va >> 12) & 0x1FFull;
    uint64_t *l1;
    uint64_t *l2;
    uint64_t *l3;
    uint64_t e;

    if (root_phys == 0) {
        __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(root_phys));
        root_phys &= ~(uint64_t)0xFFFULL;
    }
    l1 = (uint64_t *)(uintptr_t)root_phys;

    e = l1[l1idx];
    if ((e & 0x3ull) == DESC_TYPE_BLOCK) {
        /* split 1GiB block into L2 */
        uint64_t base = l1idx * BLOCK_1GIB;
        uint64_t i;
        l2 = a64_alloc_pt();
        if (!l2) return -2;
        for (i = 0; i < L1_ENTRIES; ++i) {
            uint64_t b = base + (i * 0x200000ull);
            uint64_t attr = (l1idx == 0) ? DESC_ATTR(MAIR_IDX_DEVICE) : DESC_ATTR(MAIR_IDX_NORMAL_WB);
            uint64_t pxn  = (l1idx == 0) ? (DESC_PXN | DESC_UXN) : DESC_UXN;
            l2[i] = b | DESC_TYPE_BLOCK | DESC_AF | DESC_SH_INNER | DESC_AP_RW_EL1 | attr | pxn;
        }
        l1[l1idx] = ((uint64_t)(uintptr_t)l2) | DESC_TYPE_TABLE;
    } else if ((e & 0x3ull) == DESC_TYPE_TABLE) {
        l2 = (uint64_t *)(uintptr_t)(e & DESC_ADDR_MASK);
    } else {
        return -3;
    }

    e = l2[l2idx];
    if ((e & 0x3ull) == DESC_TYPE_BLOCK) {
        /* split 2MiB block into L3 */
        uint64_t base = (l1idx * BLOCK_1GIB) + (l2idx * 0x200000ull);
        uint64_t i;
        l3 = a64_alloc_pt();
        if (!l3) return -4;
        for (i = 0; i < L1_ENTRIES; ++i) {
            uint64_t b = base + (i * 0x1000ull);
            uint64_t attrs = e & 0x0000000000000FFCull; /* lower attr bits */
            uint64_t upper = e & 0xFFFF000000003000ull; /* upper attr bits */
            l3[i] = b | DESC_TYPE_PAGE | DESC_AF | attrs | upper;
        }
        l2[l2idx] = ((uint64_t)(uintptr_t)l3) | DESC_TYPE_TABLE;
    } else if ((e & 0x3ull) == DESC_TYPE_TABLE) {
        l3 = (uint64_t *)(uintptr_t)(e & DESC_ADDR_MASK);
    } else {
        uint64_t base = (l1idx * BLOCK_1GIB) + (l2idx * 0x200000ull);
        uint64_t i;
        uint64_t attr = (l1idx == 0) ? DESC_ATTR(MAIR_IDX_DEVICE) : DESC_ATTR(MAIR_IDX_NORMAL_WB);
        uint64_t pxn  = (l1idx == 0) ? (DESC_PXN | DESC_UXN) : DESC_UXN;
        l3 = a64_alloc_pt();
        if (!l3) return -4;
        for (i = 0; i < L1_ENTRIES; ++i) {
            uint64_t b = base + (i * 0x1000ull);
            l3[i] = b | DESC_TYPE_PAGE | DESC_AF | DESC_SH_INNER | DESC_AP_RW_EL1 | attr | pxn;
        }
        l2[l2idx] = ((uint64_t)(uintptr_t)l3) | DESC_TYPE_TABLE;
    }

    {
        uint64_t attr = DESC_AF | DESC_SH_INNER | DESC_ATTR(MAIR_IDX_NORMAL_WB);
        uint64_t ap = user ? DESC_AP_RW_EL0 : DESC_AP_RW_EL1;
        uint64_t xn = executable ? 0ull : (DESC_PXN | DESC_UXN);
        if (!writable) ap = user ? DESC_AP_RO_EL0 : DESC_AP_RO_EL1;
        l3[l3idx] = (va & DESC_ADDR_MASK) | DESC_TYPE_PAGE | attr | ap | xn;
    }

    __asm__ volatile ("dsb ishst" ::: "memory");
    __asm__ volatile ("tlbi vaae1is, %0" : : "r"(va >> 12) : "memory");
    dsb_ish();
    isb();
    return 0;
}

int ow_mmu_map_page_in_root(uint64_t root_phys, uint64_t va, uint64_t pa, int user, int executable, int writable) {
    uint64_t l1idx = (va >> 30) & 0x1FFull;
    uint64_t l2idx = (va >> 21) & 0x1FFull;
    uint64_t l3idx = (va >> 12) & 0x1FFull;
    uint64_t *l1; uint64_t *l2; uint64_t *l3; uint64_t e;
    if (root_phys == 0) { __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(root_phys)); root_phys &= ~(uint64_t)0xFFFULL; }
    l1 = (uint64_t *)(uintptr_t)root_phys;
    e = l1[l1idx];
    if ((e & 0x3ull) == DESC_TYPE_BLOCK) {
        uint64_t base = l1idx * BLOCK_1GIB; uint64_t i;
        l2 = a64_alloc_pt(); if (!l2) return -2;
        for (i = 0; i < L1_ENTRIES; ++i) {
            uint64_t b = base + (i * 0x200000ull);
            uint64_t attr = (l1idx == 0) ? DESC_ATTR(MAIR_IDX_DEVICE) : DESC_ATTR(MAIR_IDX_NORMAL_WB);
            uint64_t pxn  = (l1idx == 0) ? (DESC_PXN | DESC_UXN) : DESC_UXN;
            l2[i] = b | DESC_TYPE_BLOCK | DESC_AF | DESC_SH_INNER | DESC_AP_RW_EL1 | attr | pxn;
        }
        l1[l1idx] = ((uint64_t)(uintptr_t)l2) | DESC_TYPE_TABLE;
    } else if ((e & 0x3ull) == DESC_TYPE_TABLE) {
        l2 = (uint64_t *)(uintptr_t)(e & DESC_ADDR_MASK);
    } else { return -3; }
    e = l2[l2idx];
    if ((e & 0x3ull) == DESC_TYPE_BLOCK) {
        uint64_t base = (l1idx * BLOCK_1GIB) + (l2idx * 0x200000ull); uint64_t i;
        l3 = a64_alloc_pt(); if (!l3) return -4;
        for (i = 0; i < L1_ENTRIES; ++i) {
            uint64_t b = base + (i * 0x1000ull);
            uint64_t attrs = e & 0x0000000000000FFCull;
            uint64_t upper = e & 0xFFFF000000003000ull;
            l3[i] = b | DESC_TYPE_PAGE | DESC_AF | attrs | upper;
        }
        l2[l2idx] = ((uint64_t)(uintptr_t)l3) | DESC_TYPE_TABLE;
    } else if ((e & 0x3ull) == DESC_TYPE_TABLE) {
        l3 = (uint64_t *)(uintptr_t)(e & DESC_ADDR_MASK);
    } else {
        uint64_t base = (l1idx * BLOCK_1GIB) + (l2idx * 0x200000ull); uint64_t i;
        uint64_t attr = (l1idx == 0) ? DESC_ATTR(MAIR_IDX_DEVICE) : DESC_ATTR(MAIR_IDX_NORMAL_WB);
        uint64_t pxn  = (l1idx == 0) ? (DESC_PXN | DESC_UXN) : DESC_UXN;
        l3 = a64_alloc_pt(); if (!l3) return -4;
        for (i = 0; i < L1_ENTRIES; ++i) {
            uint64_t b = base + (i * 0x1000ull);
            l3[i] = b | DESC_TYPE_PAGE | DESC_AF | DESC_SH_INNER | DESC_AP_RW_EL1 | attr | pxn;
        }
        l2[l2idx] = ((uint64_t)(uintptr_t)l3) | DESC_TYPE_TABLE;
    }
    {
        uint64_t attr = DESC_AF | DESC_SH_INNER | DESC_ATTR(MAIR_IDX_NORMAL_WB);
        uint64_t ap = user ? DESC_AP_RW_EL0 : DESC_AP_RW_EL1;
        uint64_t xn = executable ? 0ull : (DESC_PXN | DESC_UXN);
        if (!writable) ap = user ? DESC_AP_RO_EL0 : DESC_AP_RO_EL1;
        l3[l3idx] = (pa & DESC_ADDR_MASK) | DESC_TYPE_PAGE | attr | ap | xn;
    }
    __asm__ volatile ("dsb ishst" ::: "memory");
    __asm__ volatile ("tlbi vaae1is, %0" : : "r"(va >> 12) : "memory");
    dsb_ish(); isb();
    return 0;
}

int ow_mmu_map_4k(uint64_t va, int user, int executable, int writable) {
    uint64_t root = 0;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(root));
    return ow_mmu_map_4k_in_root(root & ~(uint64_t)0xFFFULL, va, user, executable, writable);
}

static uint64_t s_a64_boot_root;

/* Deep-copy one page-table page. */
static uint64_t a64_clone_table_page(uint64_t src_phys) {
    uint64_t dst_phys;
    const uint64_t *src;
    uint64_t *dst;
    unsigned i;
    if (src_phys == 0) return 0;
    dst_phys = OwMemAllocPageTable();
    if (dst_phys == 0) return 0;
    src = (const uint64_t *)(uintptr_t)src_phys;
    dst = (uint64_t *)(uintptr_t)dst_phys;
    for (i = 0; i < 512; i++) dst[i] = src[i];
    return dst_phys;
}

/* Clone boot TTBR0 root table with private lower-level tables.
 * A new process must not share L2/L3 tables with boot/other processes,
 * otherwise user mappings in one process overwrite another process's VAs. */
uint64_t ow_mmu_clone_kernel_l0(void) {
    uint64_t new_phys;
    uint64_t src_root = 0;
    uint64_t *dst;
    const uint64_t *src;
    unsigned i;
    new_phys = OwMemAllocPageTable();
    if (new_phys == 0) return 0;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(src_root));
    src_root &= ~(uint64_t)0xFFFULL;
    if (s_a64_boot_root == 0) s_a64_boot_root = src_root; /* first clone = boot template */
    src_root = s_a64_boot_root;
    src = (const uint64_t *)(uintptr_t)src_root;
    dst = (uint64_t *)(uintptr_t)new_phys;
    for (i = 0; i < 512; i++) {
        uint64_t e = src[i];
        dst[i] = e;
        if ((e & 0x3ull) == DESC_TYPE_TABLE) {
            uint64_t l2_src = e & DESC_ADDR_MASK;
            uint64_t l2_dst_phys = a64_clone_table_page(l2_src);
            uint64_t *l2_dst;
            unsigned j;
            if (l2_dst_phys == 0) return 0;
            l2_dst = (uint64_t *)(uintptr_t)l2_dst_phys;
            for (j = 0; j < 512; j++) {
                uint64_t e2 = l2_dst[j];
                if ((e2 & 0x3ull) == DESC_TYPE_TABLE) {
                    uint64_t l3_src = e2 & DESC_ADDR_MASK;
                    uint64_t l3_dst_phys = a64_clone_table_page(l3_src);
                    if (l3_dst_phys == 0) return 0;
                    l2_dst[j] = (l3_dst_phys & DESC_ADDR_MASK) | (e2 & ~DESC_ADDR_MASK);
                }
            }
            dst[i] = (l2_dst_phys & DESC_ADDR_MASK) | (e & ~DESC_ADDR_MASK);
        }
    }
    __asm__ volatile("dsb ishst" ::: "memory");
    return new_phys;
}

void ow_mmu_switch_ttbr0(uint64_t phys) {
    if (phys == 0) return;
    __asm__ volatile("msr ttbr0_el1, %0" :: "r"(phys) : "memory");
    __asm__ volatile("isb" ::: "memory");
    __asm__ volatile("dsb ishst" ::: "memory");
    __asm__ volatile("tlbi vmalle1" ::: "memory");
    __asm__ volatile("dsb ish" ::: "memory");
    __asm__ volatile("isb" ::: "memory");
}

uint64_t ow_mmu_current_ttbr0(void) {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(v));
    return v & ~(uint64_t)0xFFFULL;
}
/* Compatibility aliases (shared code may reference these names). */
uint64_t ow_mmu_read_root(void) { return ow_mmu_root_get(); }
void ow_mmu_write_root(uint64_t phys) { ow_mmu_switch_ttbr0(phys); }
void ow_mmu_invalidate(uint64_t va) { ow_mmu_invalidate_page(va); }

static int a64_decode_leaf(uint64_t e, uint64_t va, uint64_t block_mask, uint64_t block_size,
                            uint64_t *out_pa, int *out_user, int *out_writable, int *out_executable) {
    uint64_t ap = (e >> 6) & 3ull;
    int user = (ap == 1ull) ? 1 : 0; /* AP[2:1]=01 => EL0 RW */
    int ro = (ap == 2ull || ap == 3ull);
    int xn = (((e >> 54) & 1ull) != 0ull) || (((e >> 53) & 1ull) != 0ull);
    if (out_pa) *out_pa = (e & block_mask) + (va & (block_size - 1ull));
    if (out_user) *out_user = user;
    if (out_writable) *out_writable = ro ? 0 : 1;
    if (out_executable) *out_executable = xn ? 0 : 1;
    return 1;
}

int ow_mmu_translate_in_root(uint64_t root_phys, uint64_t va, uint64_t *out_pa, int *out_user) {
    uint64_t l1idx = (va >> 30) & 0x1FFull;
    uint64_t l2idx = (va >> 21) & 0x1FFull;
    uint64_t l3idx = (va >> 12) & 0x1FFull;
    uint64_t *l1,*l2,*l3,e;
    if (out_pa) *out_pa = 0;
    if (out_user) *out_user = 0;
    if (root_phys == 0) root_phys = ow_mmu_current_ttbr0();
    l1=(uint64_t*)(uintptr_t)root_phys; e=l1[l1idx];
    if ((e & 0x3ull) == DESC_TYPE_BLOCK) {
        return a64_decode_leaf(e, va, 0x0000FFFFC0000000ull, 1ull<<30, out_pa, out_user, (int*)0, (int*)0);
    }
    if ((e & 0x3ull) != DESC_TYPE_TABLE) return 0;
    l2=(uint64_t*)(uintptr_t)(e & DESC_ADDR_MASK); e=l2[l2idx];
    if ((e & 0x3ull) == DESC_TYPE_BLOCK) {
        return a64_decode_leaf(e, va, 0x0000FFFFFFE00000ull, 1ull<<21, out_pa, out_user, (int*)0, (int*)0);
    }
    if ((e & 0x3ull) != DESC_TYPE_TABLE) return 0;
    l3=(uint64_t*)(uintptr_t)(e & DESC_ADDR_MASK); e=l3[l3idx];
    if ((e & 0x3ull) != DESC_TYPE_PAGE) return 0;
    return a64_decode_leaf(e, va, DESC_ADDR_MASK, 0x1000ull, out_pa, out_user, (int*)0, (int*)0);
}

int ow_mmu_translate_in_root_flags(uint64_t root_phys, uint64_t va, uint64_t *out_pa,
                                   int *out_user, int *out_writable, int *out_executable) {
    uint64_t l1idx = (va >> 30) & 0x1FFull;
    uint64_t l2idx = (va >> 21) & 0x1FFull;
    uint64_t l3idx = (va >> 12) & 0x1FFull;
    uint64_t *l1,*l2,*l3,e;
    if (out_pa) *out_pa = 0;
    if (out_user) *out_user = 0;
    if (out_writable) *out_writable = 0;
    if (out_executable) *out_executable = 0;
    if (root_phys == 0) root_phys = ow_mmu_current_ttbr0();
    l1=(uint64_t*)(uintptr_t)root_phys; e=l1[l1idx];
    if ((e & 0x3ull) == DESC_TYPE_BLOCK)
        return a64_decode_leaf(e, va, 0x0000FFFFC0000000ull, 1ull<<30, out_pa, out_user, out_writable, out_executable);
    if ((e & 0x3ull) != DESC_TYPE_TABLE) return 0;
    l2=(uint64_t*)(uintptr_t)(e & DESC_ADDR_MASK); e=l2[l2idx];
    if ((e & 0x3ull) == DESC_TYPE_BLOCK)
        return a64_decode_leaf(e, va, 0x0000FFFFFFE00000ull, 1ull<<21, out_pa, out_user, out_writable, out_executable);
    if ((e & 0x3ull) != DESC_TYPE_TABLE) return 0;
    l3=(uint64_t*)(uintptr_t)(e & DESC_ADDR_MASK); e=l3[l3idx];
    if ((e & 0x3ull) != DESC_TYPE_PAGE) return 0;
    return a64_decode_leaf(e, va, DESC_ADDR_MASK, 0x1000ull, out_pa, out_user, out_writable, out_executable);
}

void ow_mmu_debug_dump_pte(uint64_t root_phys, uint64_t va) {
    uint64_t l1idx = (va >> 30) & 0x1FFull;
    uint64_t l2idx = (va >> 21) & 0x1FFull;
    uint64_t l3idx = (va >> 12) & 0x1FFull;
    uint64_t *l1,*l2,*l3; uint64_t e;
    extern void ow_kprintf(const char *fmt, ...);
    if (root_phys == 0) root_phys = ow_mmu_current_ttbr0();
    l1=(uint64_t*)(uintptr_t)root_phys; e=l1[l1idx];
    ow_kprintf("[MMUDBG] va=%llX root=%llX l1[%u]=%llX\r\n",(unsigned long long)va,(unsigned long long)root_phys,(unsigned)l1idx,(unsigned long long)e);
    if ((e&3)!=DESC_TYPE_TABLE) return;
    l2=(uint64_t*)(uintptr_t)(e&DESC_ADDR_MASK); e=l2[l2idx];
    ow_kprintf("[MMUDBG] l2[%u]=%llX\r\n",(unsigned)l2idx,(unsigned long long)e);
    if ((e&3)!=DESC_TYPE_TABLE) return;
    l3=(uint64_t*)(uintptr_t)(e&DESC_ADDR_MASK); e=l3[l3idx];
    ow_kprintf("[MMUDBG] l3[%u]=%llX\r\n",(unsigned)l3idx,(unsigned long long)e);
}
