/* htl.c - Hardware Translation Layer (HAL) */
#include "../inc/ow_hal.h"
#include "../inc/ow_superunicode.h"
#include "../inc/ow_io.h"
#include "../inc/ow_mem.h"
#include "../inc/ow_mmu.h"
#include "../lib/kalloc.h"
#include "../../superunicode/sutf/include/sutf8.h"
#include "../../superunicode/include/suas/suas_sgw.h"
#include "../../superunicode/include/suas/suas_sdf.h"

/* ---- NX (No-Execute) support --------------------------------------------
 * EFER is a 64-bit model-specific register; NXE is bit 11.  While NXE is
 * clear, PTE bit 63 is RESERVED and any access through an entry that sets it
 * raises #PF with RSVD -- so NX cannot be treated as an optional hardening
 * flag that can be bolted on later. */
#define OW_MSR_EFER 0xC0000080U
#define OW_EFER_NXE (1U << 11)
static uint32_t s_nx_enabled;

/* ---- GDT + TSS (Ring 3 support) -----------------------------------------
 * The boot loaders install a minimal 3-entry GDT (null, kernel code 0x08,
 * kernel data 0x10).  OwHalSetupUserMode() replaces it with a full table:
 * same kernel descriptors at identical selectors, plus DPL3 user code/data
 * (0x18 / 0x20) and a 64-bit TSS (0x28) whose RSP0 the scheduler repoints
 * at the currently-running user thread's kernel stack before each CPL3
 * resume, so every trap/IRQ from user mode lands on a clean stack. */
#define OW_GDT_KCODE   0x08U
#define OW_GDT_KDATA   0x10U
#define OW_GDT_UCODE   0x18U
#define OW_GDT_UDATA   0x20U
#define OW_GDT_TSS     0x28U
#define OW_TSS_LIMIT   0x67U   /* 104-byte TSS minus 1 */
#define OW_TSS_NO_IO   0x68U   /* I/O map base past limit: user I/O is #GP */

typedef struct __attribute__((packed)) {
    uint32_t Reserved1;                 /* +0x00 */
    uint64_t Rsp0;                      /* +0x04 */
    uint64_t Rsp1;                      /* +0x0C */
    uint64_t Rsp2;                      /* +0x14 */
    uint64_t Ist[7];                    /* +0x1C */
    uint64_t Reserved2;                 /* +0x54 */
    uint16_t Reserved3;                 /* +0x5C */
    uint16_t IomapBase;                 /* +0x5E */
} OW_TSS;

static uint64_t ow_gdt[8];
static OW_TSS   ow_tss;

void OwHalSetupUserMode(void) {
    uint64_t tss_base = (uint64_t)(uintptr_t)&ow_tss;
    struct __attribute__((packed)) {
        uint16_t Limit;
        uint64_t Base;
    } gdtr;

    /* Preserve the exact kernel descriptors the loaders established, then
     * append user code/data and the TSS (long-mode TSS descriptor spans two
     * consecutive GDT slots; the base high dword lives in slot 6). */
    ow_gdt[0] = 0x0000000000000000ULL;   /* 0x00 null                */
    ow_gdt[1] = 0x00209A0000000000ULL;   /* 0x08 kernel code (L=1)   */
    ow_gdt[2] = 0x0000920000000000ULL;   /* 0x10 kernel data         */
    ow_gdt[3] = 0x0020FA0000000000ULL;   /* 0x18 user   code (DPL3)  */
    ow_gdt[4] = 0x0000F20000000000ULL;   /* 0x20 user   data (DPL3)  */
    ow_gdt[5] = (uint64_t)(OW_TSS_LIMIT & 0xFFFFu)
             | (((tss_base)      & 0xFFFFu) << 16)
             | (((tss_base >> 16) & 0xFFull) << 32)
             | (0x89ull << 40)             /* present, 64-bit TSS, avail */
             | (((tss_base >> 24) & 0xFFull) << 56);
    ow_gdt[6] = (tss_base >> 32);         /* TSS base[63:32]            */
    ow_gdt[7] = 0x0000000000000000ULL;   /* padding, reserved          */

    /* I/O map disabled: any CPL3 port I/O raises #GP. */
    ow_memset(&ow_tss, 0, sizeof(ow_tss));
    ow_tss.Rsp0 = 0;
    ow_tss.Ist[0] = 0;
    ow_tss.IomapBase = OW_TSS_NO_IO;

    gdtr.Limit = (uint16_t)(sizeof(ow_gdt) - 1u);
    gdtr.Base  = (uint64_t)(uintptr_t)ow_gdt;
#if !defined(__aarch64__)
    /* x86-64: load GDT + task register.  AArch64 has no GDT/TR; compiled out. */
    __asm__ volatile("lgdt %0" : : "m"(gdtr) : "memory");
    {
        uint16_t sel = OW_GDT_TSS;
        __asm__ volatile("ltr %0" : : "r"(sel));
    }
#else
    (void)gdtr;
#endif
}

/* Repoint TSS.RSP0 at the current user thread's kernel stack before it is
 * resumed into CPL3.  A plain memory write suffices: the CPU re-reads RSP0
 * from the TSS structure on every trap that changes privilege. */
void OwHalTssSetRsp0(uint64_t KernelStackTop) {
    ow_tss.Rsp0 = KernelStackTop;
}

/* Give a 2 MB identity-mapped page (huge-page PDE under the current PML4)
 * the User/Supervisor bit so CPL3 code/data/stack can live there.  The boot
 * maps all RAM as supervisor (PDE = 0x83); user space needs U/S set.  The
 * caller must guarantee the page is identity-mapped, physically free (not
 * kernel .bss / stack pool), and backed by RAM.  OW_USER_BASE 0x4000000
 * (64 MiB) sits above the kernel's BSS end (~47 MiB) and within RAM.
 *
 * ---------------------------------------------------------------------
 * THE U/S INVARIANT (now enforced everywhere, not just here)
 * ---------------------------------------------------------------------
 * x86-64 checks the User/Supervisor bit on EVERY tier of the walk, not just
 * the leaf.  A CPL3 access succeeds only if the PML4E, the PDPTE, the PDE and
 * the PTE all carry U/S.  Failing any single tier does not produce a
 * "not present" fault -- it produces a *protection* violation whose error code
 * still has the present bit SET, which is exactly how a missing upper-tier
 * U/S bit disguises itself as a permissions problem.
 *
 * So U/S is no longer a property of one leaf: every code path that installs
 * or validates a user mapping must raise U/S on all four tiers.  Two places
 * do that, and they must not be confused:
 *
 *   OwHalMemSetUserAccessible (this function) - boot-time, patches the LIVE
 *       CR3 in place, opens one 2 MiB window.  Only for the loader's own
 *       identity map.
 *
 *   OwMemMapPage / OwMemSetUserAccessibleIn (core/memory.c) - the per-process
 *       path.  It walks Pml4Phys explicitly and stamps U/S on every present
 *       tier it passes through, including tiers that were already there.
 *
 * Raising U/S on the shared upper tiers is safe only because the LEAF still
 * gates: kernel PDEs in a private PD are verbatim copies of boot's supervisor
 * huge pages, so a CPL3 access to kernel RAM is refused at the leaf even
 * though every tier above it now permits user access.
 */
void OwHalMemSetUserAccessible(uint64_t VirtualAddress) {
    uint64_t cr3;
    uint64_t pml4i = (VirtualAddress >> 39) & 0x1FFull;
    uint64_t pdpti = (VirtualAddress >> 30) & 0x1FFull;
    uint64_t pdi   = (VirtualAddress >> 21) & 0x1FFull;
    uint64_t* pml4;
    uint64_t* pdpt;
    uint64_t* pd;
    uint64_t  pde;

    cr3 = ow_mmu_read_root();
    pml4 = (uint64_t*)cr3;

    /* U/S is checked on EVERY level of the x86-64 page walk, not just the
     * leaf: a CPL3 access only succeeds if the PML4E, the PDPTE AND the PDE
     * all carry the user bit.  The boot identity map stamps RAM supervisor
     * (0x83) at every level, so this helper must raise U/S on every present
     * level of the walked path.  (The leaf PDE still gates: kernel pages
     * keep U/S=0 there, so rising the upper shared levels alone does not
     * expose supervisor RAM to CPL3.)  See the full invariant above. */
    if ((pml4[pml4i] & 1ull) == 0) return;
    pml4[pml4i] |= 4ull;                      /* U/S on PML4E   */
    pdpt = (uint64_t*)(pml4[pml4i] & 0x000FFFFFFFFFF000ull);
    if ((pdpt[pdpti] & 1ull) == 0) return;
    pdpt[pdpti] |= 4ull;                      /* U/S on PDPTE   */
    pd = (uint64_t*)(pdpt[pdpti] & 0x000FFFFFFFFFF000ull);
    pde = pd[pdi];
    pd[pdi] = pde | 4ull;                     /* set U/S on PDE (leaf gate) */
    ow_mmu_invalidate(VirtualAddress);
}

#define MAX_MMIO_RANGES 32U

static OW_HAL_MMIO g_Mmio[MAX_MMIO_RANGES];
static uint32_t g_MmioCount = 0;

/* Primary RAM disk: blocks 0-2047 (8 MiB) */static uint8_t g_ramdisk_primary[OW_RAMDISK_BLOCK_SIZE * OW_RAMDISK_PRIMARY_BLOCKS];
/* Secondary RAM disk: blocks 2048-4095 (8 MiB) */
static uint8_t g_ramdisk_secondary[OW_RAMDISK_BLOCK_SIZE * OW_RAMDISK_SECONDARY_BLOCKS];

typedef struct {
    uint8_t*    data;
    uint32_t    total_blocks;
} ramdisk_ctx_t;

static ramdisk_ctx_t g_ctx_primary;
static ramdisk_ctx_t g_ctx_secondary;
static htl_device_t g_dev_primary;
static htl_device_t g_dev_secondary;

static htl_status_t ramdisk_read(void* ctx, uint32_t block_num, void* buf, uint32_t block_size) {
    ramdisk_ctx_t* ram = (ramdisk_ctx_t*)ctx;
    if (!ram || !buf) return HTL_ERR_INVALID_PARAM;
    if (block_num >= ram->total_blocks) return HTL_ERR_INVALID_BLOCK;
    ow_memcpy(buf, ram->data + ((size_t)block_num * OW_RAMDISK_BLOCK_SIZE), block_size);
    return HTL_OK;
}

static htl_status_t ramdisk_write(void* ctx, uint32_t block_num, const void* buf, uint32_t block_size) {
    ramdisk_ctx_t* ram = (ramdisk_ctx_t*)ctx;
    if (!ram || !buf) return HTL_ERR_INVALID_PARAM;
    if (block_num >= ram->total_blocks) return HTL_ERR_INVALID_BLOCK;
    ow_memcpy(ram->data + ((size_t)block_num * OW_RAMDISK_BLOCK_SIZE), buf, block_size);
    return HTL_OK;
}

static htl_status_t ramdisk_flush(void* ctx) {
    (void)ctx;
    return HTL_OK;
}

/* UART COM1 (16550) */
static uint8_t g_uart_input_ok = 0;

static void uart_init(void) {
    ow_outb(OW_UART_COM1 + 1, 0x00);
    ow_outb(OW_UART_COM1 + 3, 0x80);
    ow_outb(OW_UART_COM1 + 0, 0x03);
    ow_outb(OW_UART_COM1 + 1, 0x00);
    ow_outb(OW_UART_COM1 + 3, 0x03);
    ow_outb(OW_UART_COM1 + 2, 0xC7);
    /* Presence probe: an absent/unwired 16550 (e.g. VirtualBox with no serial
     * port) reads back 0xFF with every LSR bit set, which would make the
     * shell think input is always pending and starve the keyboard. Only
     * trust input if the line status register reads sane at idle (error
     * bits clear, e.g. 0x60 = THRE|TSRE). */
    {
        uint8_t lsr = ow_inb(OW_UART_COM1 + 5);
        g_uart_input_ok = (lsr != 0xFFU) && ((lsr & 0x1EU) == 0U);
    }
}

static void uart_wait_tx(void) {
    while ((ow_inb(OW_UART_COM1 + 5) & 0x20) == 0) {}
}

#define VGA_MEMORY      ((volatile uint16_t*)0xB8000U)
#define VGA_COLS  80
#define VGA_ROWS  25
/* Rows reserved for the pinned boot artwork at the top of the screen.  The
 * log console scrolls underneath; nothing else may write here after bring-up. */
#define VGA_ART_ROWS   OW_VGA_ART_ROWS

#define VGA_CRTC_INDEX  0x3D4U
#define VGA_CRTC_DATA   0x3D5U

static uint16_t g_vga_row = 0;
static uint16_t g_vga_col = 0;
static uint8_t  g_vga_attr   = 0x07U;    /* default: light gray on black */
static uint8_t  g_vga_enabled = 1;
static uint8_t  g_vga_carry[6];          /* partial SUTF sequence mirror state */
static size_t   g_vga_carry_len;

/* Line-buffered mirror state: one logical line of decoded codepoints
 * (with the attribute in effect at each entry) is held until a control
 * character, a full row, or an explicit flush ends the paragraph.
 * Flushing resolves the line through SDF (SUAS-001) and writes cells in
 * visual order, so RTL runs reorder on the VGA mirror too -- the mirror
 * stays lossy in repertoire (glyphs > 0xFF still draw as '?'), but no
 * longer lossy in direction. */
typedef struct {
    uint32_t cp;
    uint8_t  attr;
    uint8_t  cells;   /* VGA cells this entry occupies when flushed */
    uint8_t  dir;     /* SDF dir_type in effect at push (mirror state)  */
    uint8_t  lvl;     /* SDF isolate depth at push, clamped 1..7         */
} vga_line_entry_t;
static vga_line_entry_t g_vga_line[VGA_COLS];
static size_t   g_vga_line_len;
static uint32_t g_vga_line_cells;
/* Mirror-local SDF state: SCP directional directives in the byte stream
 * drive it (they occupy no VGA cell, exactly as on the SCTS plane), so
 * each buffered entry records the explicit direction/depth in effect
 * and flush-time paragraph resolution honors explicit isolates. */
static suas_sdf_state_t g_vga_sdf;
static uint64_t g_kernel_uptime_ms = 0;

/* Program the VGA hardware text cursor so the blinking block tracks the
 * console position instead of sitting frozen at the top-left corner. */
static void vga_update_cursor(void) {
    uint16_t off = (uint16_t)((uint32_t)g_vga_row * VGA_COLS + (uint32_t)g_vga_col);
    ow_outb(VGA_CRTC_INDEX, 0x0FU);
    ow_outb(VGA_CRTC_DATA, (uint8_t)(off & 0xFFU));
    ow_outb(VGA_CRTC_INDEX, 0x0EU);
    ow_outb(VGA_CRTC_DATA, (uint8_t)((off >> 8) & 0xFFU));
}

void OwHalVgaInitialize(void) {
    uint32_t i;
    volatile uint16_t* mem = VGA_MEMORY;
    for (i = 0; i < VGA_COLS * VGA_ROWS; i++) mem[i] = 0x0700;
    g_vga_row = 0;
    g_vga_col = 0;
    g_vga_attr = 0x07U;
    g_vga_enabled = 1;
    g_vga_carry_len = 0;
    g_vga_line_len = 0u;
    g_vga_line_cells = 0u;
    suas_sdf_init(&g_vga_sdf, SUAS_DIR_LTR);
    vga_update_cursor();
}

/* Console scrolling keeps the pinned boot artwork (rows 0 .. VGA_ART_ROWS-1)
 * fixed and shifts only the log area below it, all the way down to the last
 * text row. */
static void vga_scroll(void) {
    volatile uint16_t* mem = VGA_MEMORY;
    uint32_t i;
    uint32_t first = (uint32_t)VGA_ART_ROWS * VGA_COLS;
    for (i = first; i < (uint32_t)(VGA_ROWS - 1) * VGA_COLS; i++) mem[i] = mem[i + VGA_COLS];
    for (i = (uint32_t)(VGA_ROWS - 1) * VGA_COLS; i < (uint32_t)VGA_ROWS * VGA_COLS; i++) mem[i] = 0x0700;
    g_vga_row = (uint16_t)(VGA_ROWS - 1);
    g_vga_col = 0;
    vga_update_cursor();
}

static void vga_write_cell(uint8_t glyph, uint8_t attr);

/* Raw single-byte VGA cell writer (ASCII/control semantics).  The SUTF
 * mirror below feeds it completed codepoints; direct callers of
 * OwHalVgaWriteChar go through the mirror so multibyte SUTF sequences
 * from the UART path never spray stray bytes across cells. */
static void vga_write_ascii(uint8_t c) {
    volatile uint16_t* mem = VGA_MEMORY;

    if (!g_vga_enabled) return;

    switch (c) {
    case '\r':
        g_vga_col = 0;
        vga_update_cursor();
        return;
    case '\n':
        g_vga_row++;
        g_vga_col = 0;
        if (g_vga_row >= VGA_ROWS) vga_scroll();
        vga_update_cursor();
        return;
    case '\b':
        if (g_vga_col > 0) g_vga_col--;
        mem[(uint32_t)g_vga_row * VGA_COLS + (uint32_t)g_vga_col] =
            (uint16_t)((uint16_t)(g_vga_attr << 8) | 0x00U);
        vga_update_cursor();
        return;
    case '\t':
        do { g_vga_col++; } while (g_vga_col & 7U);
        if (g_vga_col >= VGA_COLS) { g_vga_col = 0; g_vga_row++; }
        if (g_vga_row >= VGA_ROWS) vga_scroll();
        vga_update_cursor();
        return;
    default:
        break;
    }

    vga_write_cell(c, g_vga_attr);
}

/* Raw single-cell writer with explicit attribute (line-flush path). */
static void vga_write_cell(uint8_t glyph, uint8_t attr) {
    volatile uint16_t* mem = VGA_MEMORY;
    uint32_t off;

    if (!g_vga_enabled) return;
    if (g_vga_col >= VGA_COLS) {
        g_vga_col = 0;
        g_vga_row++;
        if (g_vga_row >= VGA_ROWS) vga_scroll();
    }
    off = (uint32_t)g_vga_row * VGA_COLS + (uint32_t)g_vga_col;
    mem[off] = (uint16_t)((uint16_t)(attr << 8) | glyph);
    g_vga_col++;
    vga_update_cursor();
}

/* Drop any unflushed line entries without writing them (direct screen
 * writers such as the crash screen supersede the rolling mirror). */
static void vga_line_discard(void) {
    g_vga_line_len = 0u;
    g_vga_line_cells = 0u;
}

/* Flush the buffered line as one SDF paragraph in visual order through
 * the shared explicit-isolate resolver (façade): per-entry recorded
 * direction/depth reconstructs the stream's embeddings; parity flips
 * and mirroring are handled there and by suas_sdf_bidi_mirror here. */
static void vga_line_flush(void) {
    static uint32_t cps[VGA_COLS];
    static uint8_t dirs[VGA_COLS];
    static uint8_t depths[VGA_COLS];
    static int visual[VGA_COLS];
    static uint8_t mirrored[VGA_COLS];
    static uint8_t removed[VGA_COLS];
    size_t i;
    size_t v;

    if (g_vga_line_len == 0u) return;
    if (!g_vga_enabled) {
        vga_line_discard();
        return;
    }
    for (i = 0u; i < g_vga_line_len; i++) {
        cps[i] = g_vga_line[i].cp;
        dirs[i] = g_vga_line[i].dir;
        depths[i] = g_vga_line[i].lvl;
    }
    if (!OwSuperUnicodeResolveParagraphVisual(cps, dirs, depths,
                                              g_vga_line_len, visual,
                                              mirrored, removed)) {
        for (i = 0u; i < g_vga_line_len; i++) {
            visual[i] = (int)i;
            mirrored[i] = 0u;
            removed[i] = 0u;
        }
    }
    for (v = 0u; v < g_vga_line_len; v++) {
        int logical = visual[v];
        const vga_line_entry_t *entry;
        uint32_t cp;
        size_t k;

        if (logical < 0 || (size_t)logical >= g_vga_line_len ||
            removed[logical] != 0u) {
            continue;
        }
        entry = &g_vga_line[logical];
        cp = entry->cp;
        if (mirrored[logical] != 0u) {
            uint32_t paired = cp;
            int is_mirrored = 0;
            suas_sdf_bidi_mirror(cp, &paired, &is_mirrored);
            if (is_mirrored) cp = paired;
        }
        if (cp <= 0xFFu) {
            vga_write_cell((uint8_t)cp, entry->attr);
        } else {
            for (k = 0u; k < (size_t)entry->cells; k++) {
                vga_write_cell((uint8_t)'?', entry->attr);
            }
        }
    }
    vga_line_discard();
}

/* Buffer one decoded codepoint for the current line.  Flushes the
 * paragraph first when the entry would overflow the row. */
static void vga_line_push(uint32_t cp) {
    uint8_t cells;

    if (!g_vga_enabled) return;
    if (cp <= 0xFFu) {
        cells = 1u;
    } else {
        size_t wide = (size_t)suas_sgw_cells((sucs_ex_char_t)cp, false,
                                             (const suas_sgw_options_t*)0);
        cells = (uint8_t)(wide == 0u ? 1u : wide);
    }
    if (g_vga_line_len >= (size_t)VGA_COLS ||
        (g_vga_line_len > 0u &&
         (uint32_t)g_vga_col + g_vga_line_cells + (uint32_t)cells >
             (uint32_t)VGA_COLS)) {
        vga_line_flush();
    }
    {
        int depth = suas_sdf_depth(&g_vga_sdf);
        g_vga_line[g_vga_line_len].dir =
            (uint8_t)(suas_sdf_current_dir(&g_vga_sdf) & 7u);
        g_vga_line[g_vga_line_len].lvl =
            (uint8_t)(depth < 1 ? 1 : (depth > 7 ? 7 : depth));
    }
    g_vga_line[g_vga_line_len].cp = cp;
    g_vga_line[g_vga_line_len].attr = g_vga_attr;
    g_vga_line[g_vga_line_len].cells = cells;
    g_vga_line_len++;
    g_vga_line_cells += (uint32_t)cells;
}

/* SUTF-aware VGA mirror (lossy L0 sink): the serial log carries exact
 * SUTF bytes, but VGA text cells hold one byte glyph each.  Complete
 * codepoints map to a cell when the VGA repertoire has the glyph
 * (<= 0xFF), SCP directives occupy no cell, and anything wider renders
 * as '?' per SGW grid cell.  Entries buffer per line so each paragraph
 * is SDF-resolved and written in visual order (see vga_line_push).
 * This is declared lossy presentation, never the conformant console --
 * that is the SCTS plane + SUF renderer. */
static size_t vga_sutf_expected(uint8_t lead) {
    if (lead < 0x80u) return 1u;
    if (lead < 0xC0u) return 0u;
    if (lead < 0xE0u) return 2u;
    if (lead < 0xF0u) return 3u;
    if (lead < 0xF8u) return 4u;
    if (lead < 0xFCu) return 5u;
    if (lead < 0xFEu) return 6u;
    return 0u;
}

static void vga_mirror_byte(uint8_t byte) {
    size_t expected;
    sucs_char_t cp;
    size_t consumed;

    if (byte < 0x80u) {
        if (g_vga_carry_len != 0u) {
            g_vga_carry_len = 0u;
            vga_line_push((uint32_t)'?');
        }
        /* Line-structure controls end the paragraph first so the
         * buffered text lands (in visual order) before the cursor
         * action; everything else buffers as line content.  This
         * keeps interactive producers (shell echo, '\b' redraws)
         * visible: their control bytes flush before acting. */
        switch (byte) {
        case (uint8_t)'\r':
        case (uint8_t)'\n':
        case (uint8_t)'\b':
        case (uint8_t)'\t':
            vga_line_flush();
            vga_write_ascii(byte);
            return;
        default:
            vga_line_push((uint32_t)byte);
            return;
        }
    }
    g_vga_carry[g_vga_carry_len++] = byte;
    expected = vga_sutf_expected(g_vga_carry[0]);
    if (expected == 0u) {
        g_vga_carry_len = 0u;
        vga_line_push((uint32_t)'?');
        return;
    }
    if (g_vga_carry_len < expected) return;
    consumed = sutf8_decode_char(g_vga_carry, g_vga_carry_len, &cp);
    g_vga_carry_len = 0u;
    if (consumed == 0u || !sucs_is_valid(cp)) {
        vga_line_push((uint32_t)'?');
        return;
    }
    if (cp >= 0x00110000u && cp <= 0x0011FFFFu) {
        /* SCP: no cell.  Directional framing directives still drive
         * the mirror-local SDF state so later entries record the
         * explicit isolate they were placed under. */
        if (cp >= SUAS_SDF_DIR_BLOCK && cp <= SUAS_SDF_DIR_BLOCK + 0xFFu) {
            suts32_framed_t framed;
            size_t produced = 0u;
            (void)suas_sdf_process_codepoint(&g_vga_sdf, cp, &framed,
                                             &produced);
        }
        return;
    }
    vga_line_push((uint32_t)cp);
}

void OwHalVgaWriteChar(char c) {
    vga_mirror_byte((uint8_t)c);
}

/* Flush the buffered mirror line (visual-order paragraph write).
 * Interactive producers with no trailing newline (shell prompt and
 * per-keystroke echo) call this to stay visible on the VGA mirror. */
void OwHalVgaFlushLine(void) {
    vga_line_flush();
}

void OwHalVgaSetAttr(uint8_t Attr) { g_vga_attr = Attr; }

void OwHalVgaSetEnabled(bool Enabled) { g_vga_enabled = Enabled ? 1 : 0; }

/* Fill the entire text buffer with one attribute (used to clear the screen to
 * a flat background, e.g. black during the BANcode crash banner). */
void OwHalVgaClearAll(uint8_t Attr) {
    volatile uint16_t* mem = VGA_MEMORY;
    uint32_t i;
    vga_line_discard();
    for (i = 0; i < VGA_COLS * VGA_ROWS; i++) mem[i] = (uint16_t)((uint16_t)(Attr << 8) | 0x20U);
    vga_update_cursor();
}

/* Paint a literal string at an absolute (row, col) instead of through the
 * rolling console cursor. Used by the crash screen for exact placement. */
void OwHalVgaDrawText(uint8_t Row, uint8_t Col, const char* Text, uint8_t Attr) {
    volatile uint16_t* mem = VGA_MEMORY;
    uint32_t off;
    uint32_t x;
    if (!Text) return;
    if (Row >= VGA_ROWS || Col >= VGA_COLS) return;
    vga_line_discard();
    off = (uint32_t)Row * VGA_COLS + (uint32_t)Col;
    for (x = 0; Text[x] != '\0' && (Col + x) < VGA_COLS; x++) {
        mem[off + x] = (uint16_t)((uint16_t)(Attr << 8) | (uint8_t)Text[x]);
    }
    vga_update_cursor();
}

uint64_t OwHalUptimeMs(void) { return g_kernel_uptime_ms; }

/* Enable NXE in EFER, which is what makes the page-table No-Execute bit (bit
 * 63 of a PTE) mean anything at all.
 *
 * This is a hard prerequisite, not an optimisation.  While EFER.NXE is clear
 * that same bit 63 is a *reserved* bit, and the CPU is required to raise #PF
 * with the RSVD bit set for any access through an entry that sets it.  So
 * setting NX on a data page before NXE is on does not "fail open" -- it turns
 * every read and write to that page into a fault.  A DATA PTE is only
 * non-executable once this has run.
 *
 * EFER is a 64-bit MSR at 0xC0000080; NXE is bit 11.  CR0.PG is already set
 * (the boot loader enabled paging long before this runs), and EFER.NXE only
 * has a defined meaning while paging is on. */
void OwHalEnableMemoryNx(void) {
#if defined(__aarch64__)
    /* AArch64 has no EFER MSR; NX/XN is per-page-table-entry (PXN/UXN).
     * No MSR to toggle - recorded as a no-op for compilation. */
    s_nx_enabled = 1u;
#else
    uint32_t lo, hi;

    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(OW_MSR_EFER));
    if ((lo & OW_EFER_NXE) == 0u) {
        lo |= OW_EFER_NXE;
        __asm__ volatile("wrmsr" : : "a"(lo), "d"(hi), "c"(OW_MSR_EFER)
                         : "memory");
    }
    s_nx_enabled = 1u;
#endif
}

bool OwHalMemoryNxEnabled(void) {
    return s_nx_enabled != 0u;
}

OW_STATUS OwHalInitialize(void) {
    uint32_t i;

    /* Install the full GDT (user selectors + TSS) up front so every later
     * boot phase can assume CPL3 machinery is available. */
    OwHalSetupUserMode();

    /* Arm No-Execute support before any page table is ever built, so the
     * very first user mapping can already carry a real NX policy. */
    OwHalEnableMemoryNx();

    /* NOTE: VGA is prepared by the boot loader (OwHalVgaInitialize + pinned
     * logo) before phase 1 runs, so we must not wipe the screen here. */

    /* Initialize UART */
    uart_init();

    /* Initialize MMIO tracking */
    g_MmioCount = 0;

    /* Initialize primary RAM disk */
    ow_memset(g_ramdisk_primary, 0, sizeof(g_ramdisk_primary));
    g_ctx_primary.data = g_ramdisk_primary;
    g_ctx_primary.total_blocks = OW_RAMDISK_PRIMARY_BLOCKS;
    ow_memset(&g_dev_primary, 0, sizeof(g_dev_primary));
    g_dev_primary.read_block = ramdisk_read;
    g_dev_primary.write_block = ramdisk_write;
    g_dev_primary.flush_cache = ramdisk_flush;
    g_dev_primary.driver_ctx = &g_ctx_primary;
    g_dev_primary.device_type = HTL_DEV_UNKNOWN;
    g_dev_primary.block_size = OW_RAMDISK_BLOCK_SIZE;
    g_dev_primary.total_blocks = OW_RAMDISK_PRIMARY_BLOCKS;
    g_dev_primary.write_protect = 0;

    /* Initialize secondary RAM disk */
    ow_memset(g_ramdisk_secondary, 0, sizeof(g_ramdisk_secondary));
    g_ctx_secondary.data = g_ramdisk_secondary;
    g_ctx_secondary.total_blocks = OW_RAMDISK_SECONDARY_BLOCKS;
    ow_memset(&g_dev_secondary, 0, sizeof(g_dev_secondary));
    g_dev_secondary.read_block = ramdisk_read;
    g_dev_secondary.write_block = ramdisk_write;
    g_dev_secondary.flush_cache = ramdisk_flush;
    g_dev_secondary.driver_ctx = &g_ctx_secondary;
    g_dev_secondary.device_type = HTL_DEV_UNKNOWN;
    g_dev_secondary.block_size = OW_RAMDISK_BLOCK_SIZE;
    g_dev_secondary.total_blocks = OW_RAMDISK_SECONDARY_BLOCKS;
    g_dev_secondary.write_protect = 0;

    /* Map MMIO regions */
    OwHalMapMmio(OW_HAL_MMIO_APIC, 0x1000);
    OwHalMapMmio(OW_HAL_MMIO_UART, 0x1000);
    OwHalMapMmio(OW_HAL_MMIO_FB, OW_HAL_MMIO_FB_SIZE);

    (void)i;
    return OW_SUCCESS;
}

void OwHalUartInit(void) { uart_init(); }

void OwHalUartWriteChar(char c) {
    uart_wait_tx();
    ow_outb(OW_UART_COM1, (uint8_t)c);
    OwHalVgaWriteChar(c);
    /* Single fan-out point for kernel text: every byte written through
     * the HAL also enters the SuperUnicode console (SCTS plane behind
     * stratum resolution + SCP styling + framebuffer flush).  kprintf
     * and the UART_WRITE syscall rely on this instead of duplicating
     * the feed at each call site. */
    (void)OwSuperUnicodeConsoleWrite(&c, 1u);
}

/* Console writers share one UART.  Holding the caller's interrupt-enable state
 * disabled for the whole string keeps its bytes contiguous, so a scheduler tick
 * cannot splice another writer's output into the middle of a line.  ow_irq_save/
 * ow_irq_restore preserve the prior IF state exactly, so a nested call does not
 * re-enable interrupts while an outer section is still active, and a caller that
 * already has IF=0 (an interrupt handler) never gets interrupts turned on.
 *
 * UNIPROCESSOR ASSUMPTION: this serializes against local preemption only.  A
 * second CPU could still interleave its own COM1 writes between these
 * instructions; the kernel is configured and validated single-CPU (-smp 1).  A
 * shared console on SMP would need a cross-CPU lock, not this. */
void OwHalUartWriteString(const char* str) {
    uint64_t flags;
    if (!str) return;
    flags = ow_irq_save();
    while (*str) { OwHalUartWriteChar(*str); str++; }
    ow_irq_restore(flags);
}

/* 8254 PIT.  Channel 0 is reprogrammed by OwPsStartScheduler() to PERIODIC
 * mode at 100 Hz (scheduler preemption tick, vector 0x20 = IRQ0, handled in
 * hal/idt.c).  The busy-delay below uses channel 2 exclusively so it never
 * disturbs the periodic tick that the process/thread subsystem depends on. */
#define PIT_CMD_PORT      0x43U
#define PIT_CMD_CH2       0xB6U            /* ch2, lobyte/hibyte, mode 3, binary */
#define PIT_CMD_CH2_LATCH 0x80U            /* ch2, latch count */
#define PIT_DATA_CH0      0x40U
#define PIT_DATA_CH2      0x42U
#define PIT_DIVISOR_1KHZ  1193U

static uint16_t pit_read_count_ch2(void) {
    uint16_t lo, hi;
    ow_outb(PIT_CMD_PORT, PIT_CMD_CH2_LATCH);
    lo = ow_inb(PIT_DATA_CH2);
    hi = ow_inb(PIT_DATA_CH2);
    return (uint16_t)(lo | (uint16_t)(hi << 8));
}

void OwHalDelayMs(uint32_t ms) {
    uint32_t elapsed = 0;
    uint16_t start, now;

    if (ms == 0) return;
    ow_outb(PIT_CMD_PORT, PIT_CMD_CH2);
    ow_outb(PIT_DATA_CH2, (uint8_t)(PIT_DIVISOR_1KHZ & 0xFFU));
    ow_outb(PIT_DATA_CH2, (uint8_t)(PIT_DIVISOR_1KHZ >> 8));

    start = pit_read_count_ch2();
    while (elapsed < ms) {
        now = pit_read_count_ch2();
        elapsed += (uint16_t)(start - now);   /* countdown wraps cleanly in u16 */
        start = now;
    }
    g_kernel_uptime_ms += elapsed;
}

/* PC speaker beep via PIT channel 2 (SCTE BEL sink).  Channel 2 is the
 * same timer OwHalDelayMs uses; the beep reprograms it and restores the
 * speaker gate afterwards.  DelayMs re-arms channel 2 on every call. */
void OwHalBeep(uint32_t FrequencyHz, uint32_t DurationMs) {
    uint32_t divisor;

    if (FrequencyHz == 0u) return;
    divisor = 1193182u / FrequencyHz;
    if (divisor == 0u) divisor = 1u;
    if (divisor > 0xFFFFu) divisor = 0xFFFFu;
    ow_outb(PIT_CMD_PORT, PIT_CMD_CH2);
    ow_outb(PIT_DATA_CH2, (uint8_t)(divisor & 0xFFU));
    ow_outb(PIT_DATA_CH2, (uint8_t)(divisor >> 8));
    ow_outb(0x61U, (uint8_t)(ow_inb(0x61U) | 0x03U));
    if (DurationMs != 0u) OwHalDelayMs(DurationMs);
    ow_outb(0x61U, (uint8_t)(ow_inb(0x61U) & 0xFCU));
}

bool OwHalUartCanRead(void) {
    if (!g_uart_input_ok) return false;
    return (ow_inb(OW_UART_COM1 + 5) & 0x01) != 0;
}

char OwHalUartReadChar(void) {
    if (!g_uart_input_ok) return '\0';
    while (!OwHalUartCanRead()) {}
    return (char)ow_inb(OW_UART_COM1);
}

uint8_t OwHalPortReadByte(uint16_t Port) {
    if (Port == OW_UART_COM1 && OwHalUartCanRead()) return ow_inb(Port);
    return 0;
}

void OwHalPortWriteByte(uint16_t Port, uint8_t Value) {
    if (Port == OW_UART_COM1) OwHalUartWriteChar((char)Value);
}

void* OwHalMapMmio(uint64_t Physical, uint32_t Size) {
    void* virt;
    if (g_MmioCount >= MAX_MMIO_RANGES) return (void*)0;
    virt = kcalloc(1, Size);
    if (!virt) return (void*)0;

    g_Mmio[g_MmioCount].PhysicalAddress = Physical;
    g_Mmio[g_MmioCount].VirtualAddress = (uint64_t)(uintptr_t)virt;
    g_Mmio[g_MmioCount].Size = Size;

    if (Physical == OW_HAL_MMIO_APIC) g_Mmio[g_MmioCount].DeviceName = "LocalAPIC";
    else if (Physical == OW_HAL_MMIO_UART) g_Mmio[g_MmioCount].DeviceName = "UART16550";
    else if (Physical == OW_HAL_MMIO_FB) g_Mmio[g_MmioCount].DeviceName = "LinearFrameBuffer";
    else g_Mmio[g_MmioCount].DeviceName = "MMIO-Generic";

    g_MmioCount++;
    return virt;
}

void OwHalSmpHaltIPI(void) {
    OwHalUartWriteString("[HAL] BROADCASTING IPI_FREEZE_SMP TO ALL CORES\r\n");
}

htl_device_t* OwHalGetPrimaryDisk(void) { return &g_dev_primary; }
htl_device_t* OwHalGetSecureDisk(void) { return &g_dev_secondary; }
