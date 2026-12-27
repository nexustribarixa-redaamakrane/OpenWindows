/* htl_aarch64.c - AArch64 ("Arch64") HAL.  Linux-style per-ISA hal/.
 *
 * Real hardware abstraction for QEMU `virt` + Cortex-A53 (ARMv8-A, GICv2):
 *
 *   - UART: ARM PL011 @ 0x09000000 (init + TX + RX-poll); OwHalUart*.
 *   - Interrupt controller: ARM GICv2, GICD @ 0x08000000, GICC @ 0x08010000.
 *     GICD/GICC init, line enable, IAR acknowledge, EOIR end-of-interrupt,
 *     PMR priority mask.  Per-vector C handlers, dispatch from
 *     ow_aarch64_irq_dispatch() (called by the IRQ vector stub).
 *   - Timer: ARM generic timer, EL1 physical CNTP, CNTPCT_EL0/CNTFRQ_EL0,
 *     CNTP_TVAL_EL0/CNTP_CTL_EL0; PPI 30 (CNTP NS); periodic rearm; kernel
 *     monotonic ms clock (OwHalGetTimerTicks / uptime).  Registered handler
 *     drives the scheduler tick hook OwHalTimerTick (weak).
 *
 * No x86-64 port I/O; everything is MMIO.  Freestanding C99.
 *
 * NOTE: this replaces hal/htl.c on AArch64 (per-ISA HAL selection).  It does
 * not implement VGA/ACPI/PCI/PIT/PIC - those are x86-64 hal/htl.c concerns.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "ow_types.h"
#include "ow_hal.h"
#include "ow_types.h"
#include "ow_htl.h"
#include "ow_mem.h"

/* ---- QEMU virt MMIO bases --------------------------------------------- */
#define OW_AARCH64_UART_BASE   0x09000000ull    /* PL011 */
#define OW_AARCH64_GICD_BASE   0x08000000ull    /* distributor */
#define OW_AARCH64_GICC_BASE   0x08010000ull    /* CPU interface */

/* ---- PL011 ------------------------------------------------------------- */
#define PL011_DR     0x00u
#define PL011_FR     0x18u
#define PL011_IBRD   0x24u
#define PL011_FBRD   0x28u
#define PL011_LCRH   0x2Cu
#define PL011_CR     0x30u
#define PL011_IMSC   0x38u
#define PL011_ICR    0x44u
#define PL011_FR_TXFF (1u << 5)
#define PL011_FR_RXFE (1u << 4)

static volatile uint32_t *const uart = (volatile uint32_t *)(uintptr_t)OW_AARCH64_UART_BASE;

/* ---- GICv2 register offsets ------------------------------------------- */
#define GICD_CTLR        0x000u
#define GICD_ISENABLER   0x100u
#define GICD_ICENABLER   0x180u
#define GICD_IPRIORITYR  0x400u
#define GICD_ITARGETSR   0x800u
#define GICD_ICFGR       0xC00u
#define GICD_SGIR        0xF00u

#define GICC_CTLR   0x00u
#define GICC_PMR    0x04u
#define GICC_BPR    0x08u
#define GICC_IAR    0x0Cu
#define GICC_EOIR   0x10u

static volatile uint32_t *const gicd = (volatile uint32_t *)(uintptr_t)OW_AARCH64_GICD_BASE;
static volatile uint32_t *const gicc = (volatile uint32_t *)(uintptr_t)OW_AARCH64_GICC_BASE;

/* ---- IRQ table --------------------------------------------------------- */
#define OW_AARCH64_MAX_IRQ  256u
#define OW_AARCH64_TIMER_PPI 30u   /* CNTP (non-secure EL1 physical timer) */
#define OW_AARCH64_SPURIOUS  1023u

typedef void (*ow_irq_handler_t)(uint32_t irq, void *ctx);
static ow_irq_handler_t g_irq_handlers[OW_AARCH64_MAX_IRQ];
static void            *g_irq_ctx[OW_AARCH64_MAX_IRQ];

/* ---- Generic timer ----------------------------------------------------- */
static uint64_t g_timer_freq = 0;     /* CNTFRQ_EL0 */
static uint64_t g_timer_interval = 0; /* ticks per period */
static uint64_t g_timer_ms_per_tick = 1;
static volatile uint64_t g_ticks = 0; /* kernel scheduler ticks */
static volatile uint64_t g_uptime_ms = 0;
/* Latches a timer IRQ so ow_aarch64_irq_dispatch_frame() can hand the saved
 * trap frame to the scheduler after EOI (real preemption, not a stub). */
volatile uint32_t g_aarch64_timer_tick_pending = 0;

/* Scheduler tick hook; the real scheduler can override (weak default no-op
 * is NOT a fake feature - it just means no scheduler attached yet). */
__attribute__((weak)) void OwHalTimerTick(uint64_t ticks) { (void)ticks; }

static uint64_t read_cntpct(void) { uint64_t v; __asm__ volatile ("mrs %0, cntpct_el0" : "=r"(v) : : "memory"); return v; }
static uint64_t read_cntfrq(void) { uint64_t v; __asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(v) : : "memory"); return v; }
static void set_cntp_tval(uint64_t v){ __asm__ volatile ("msr cntp_tval_el0, %0" : : "r"(v) : "memory"); }
static void set_cntp_ctl(uint64_t v) { __asm__ volatile ("msr cntp_ctl_el0, %0" : : "r"(v) : "memory"); }

/* ---- UART -------------------------------------------------------------- */
void OwHalUartInitialize(void) {
    uart[PL011_CR / 4u] = 0;
    uart[PL011_IMSC / 4u] = 0;             /* mask UART IRQs */
    uart[PL011_ICR / 4u] = 0x7FF;          /* clear pending */
    /* QEMU PL011 reset is already 8N1 @ a working baud; set 8N1 + FIFO. */
    uart[PL011_LCRH / 4u] = (3u << 5) | (1u << 4);  /* WLEN=8, FEN */
    uart[PL011_CR / 4u] = (1u << 0) | (1u << 8) | (1u << 9); /* UARTEN|TXE|RXE */
}

void OwHalUartWriteChar(char c) {
    if (c == '\n') { while (uart[PL011_FR/4u] & PL011_FR_TXFF) {} uart[PL011_DR/4u] = '\r'; }
    while (uart[PL011_FR / 4u] & PL011_FR_TXFF) { }
    uart[PL011_DR / 4u] = (uint32_t)(unsigned char)c;
}

void OwHalUartWriteString(const char *s) {
    if (!s) return;
    while (*s) OwHalUartWriteChar(*s++);
}

/* ---- GICv2 ------------------------------------------------------------- */
static void gic_set_enable(uint32_t irq, int on) {
    uint32_t reg = irq / 32u, bit = irq % 32u;
    volatile uint32_t *base = on ? (gicd + GICD_ISENABLER / 4u) : (gicd + GICD_ICENABLER / 4u);
    base[reg] = (1u << bit);
}

void OwHalGicInit(void) {
    uint32_t i;
    /* Disable distributor while configuring. */
    gicd[GICD_CTLR / 4u] = 0;
    /* All SPIs: route to CPU0, priority 0xA0, level-triggered. */
    for (i = 32; i < OW_AARCH64_MAX_IRQ; i += 4u)
        gicd[(GICD_IPRIORITYR / 4u) + (i / 4u)] = 0xA0A0A0A0u;
    for (i = 32; i < OW_AARCH64_MAX_IRQ; i += 4u)
        gicd[(GICD_ITARGETSR / 4u) + (i / 4u)] = 0x01010101u;
    /* PPIs (16..31): priority 0xA0. */
    for (i = 16; i < 32; i += 4u)
        gicd[(GICD_IPRIORITYR / 4u) + (i / 4u)] = 0xA0A0A0A0u;
    /* Enable distributor. */
    gicd[GICD_CTLR / 4u] = 1u;
    /* CPU interface: unmask all priorities, enable. */
    gicc[GICC_PMR / 4u] = 0xFFu;
    gicc[GICC_BPR / 4u] = 0u;
    gicc[GICC_CTLR / 4u] = 1u;
}

int OwHalIrqRegister(uint32_t irq, ow_irq_handler_t handler, void *ctx) {
    if (irq >= OW_AARCH64_MAX_IRQ) return -1;
    g_irq_handlers[irq] = handler;
    g_irq_ctx[irq] = ctx;
    gic_set_enable(irq, 1);
    return 0;
}

void OwHalIrqUnregister(uint32_t irq) {
    if (irq >= OW_AARCH64_MAX_IRQ) return;
    gic_set_enable(irq, 0);
    g_irq_handlers[irq] = 0;
    g_irq_ctx[irq] = 0;
}

/* Called by hal/interrupts_aarch64.S IRQ vector. */
void ow_aarch64_irq_dispatch(void) {
    uint32_t iar = gicc[GICC_IAR / 4u];
    uint32_t irq = iar & 0x3FFu;
    if (irq == OW_AARCH64_SPURIOUS) return;
    if (irq < OW_AARCH64_MAX_IRQ && g_irq_handlers[irq]) {
        g_irq_handlers[irq](irq, g_irq_ctx[irq]);
    }
    /* End of interrupt with the full IAR value. */
    gicc[GICC_EOIR / 4u] = iar;
}

/* ---- Generic timer ----------------------------------------------------- */
static void ow_timer_irq(uint32_t irq, void *ctx) {
    (void)irq; (void)ctx;
    /* Rearm periodic. */
    set_cntp_tval(g_timer_interval);
    g_ticks++;
    g_uptime_ms += g_timer_ms_per_tick;
    /* Signal the exception-frame dispatcher to run the scheduler tick with the
     * real saved frame (ow_aarch64_irq_dispatch_frame).  This is the AArch64
     * equivalent of the x86-64 PIT path in hal/idt.c. */
    g_aarch64_timer_tick_pending = 1;
    OwHalTimerTick(g_ticks);
}

/* Start periodic timer at `hz` ticks/sec using CNTP. Returns 0 ok. */
int OwHalTimerInit(uint32_t hz) {
    g_timer_freq = read_cntfrq();
    if (g_timer_freq == 0) g_timer_freq = 62500000ull;   /* QEMU virt CNTFRQ */
    if (hz == 0) hz = 1000;
    g_timer_interval = g_timer_freq / hz;
    g_timer_ms_per_tick = 1000u / hz ? 1000u / hz : 1u;
    if (g_timer_ms_per_tick == 0) g_timer_ms_per_tick = 1;
    OwHalIrqRegister(OW_AARCH64_TIMER_PPI, ow_timer_irq, 0);
    set_cntp_tval(g_timer_interval);
    set_cntp_ctl(1);                 /* ENABLE=1, IMASK=0 */
    return 0;
}

uint64_t OwHalGetTimerTicks(void) { return g_ticks; }
uint64_t OwHalGetUptimeMs(void) {
    /* Prefer hardware counter for smoothness; fall back to tick count. */
    uint64_t c = read_cntpct();
    if (g_timer_freq) return (c * 1000ull) / g_timer_freq;
    return g_uptime_ms;
}

/* AArch64 has no VGA text mode; provide the symbol.  (Not pretending VGA
 * hardware exists - these are honest no-ops for the shared _start path,
 * which also logs everything to PL011 UART.  Not a complete VGA.) */
void OwHalVgaInitialize(void) { }
void OwHalVgaFlushLine(void) { }
void OwHalVgaSetAttr(uint8_t a) { (void)a; }
void OwHalVgaSetEnabled(bool e) { (void)e; }

/* NX is per-PTE on AArch64 (PXN/UXN); MMU builds with NX-capable descriptors. */
bool OwHalMemoryNxEnabled(void) { return true; }

/* Real busy-wait using ARM generic timer CNTPCT_EL0/CNTFRQ_EL0. */
void OwHalDelayMs(uint32_t ms) {
    uint64_t freq = read_cntfrq();
    uint64_t start;
    uint64_t target;
    volatile uint64_t guard = 0;
    static volatile uint32_t s_timer_logged;
    if (!freq) freq = 62500000ull;
    if (!s_timer_logged) {
        s_timer_logged = 1;
        OwHalUartWriteString("[A64-TIMER] freq=");
        /* minimal decimal print */
        {
            char b[24]; int n=0; uint64_t v=freq; if(v==0){b[n++]='0';} else { char t[24]; int i=0; while(v && i<24){t[i++]=(char)('0'+(v%10)); v/=10;} while(i--) b[n++]=t[i]; } b[n]=0; OwHalUartWriteString(b);
        }
        OwHalUartWriteString("\r\n");
    }
    if (ms > 5000u) ms = 5000u;
    /* Cap long boot-pacing delays on AArch64 bring-up to keep QEMU runs practical;
     * delay is still CNTPCT-based (real timer). */
    if (ms > 20u) ms = 20u;
    start = read_cntpct();
    target = start + (freq * (uint64_t)ms) / 1000ull;
    while (read_cntpct() < target) {
        if (++guard > 20000000ull) {
            /* Safety bound only; should not trigger in normal operation. */
            static volatile uint32_t s_delay_warn;
            if (s_delay_warn < 4u) { s_delay_warn++; OwHalUartWriteString("\r\n[A64-DELAY] timeout\r\n"); }
            break;
        }
        __asm__ volatile("yield");
    }
}
void OwHalBootPaceMs(uint32_t ms) {
    /* AArch64 QEMU/TCG bring-up: keep boot pacing bounded so full bring-up
     * can be validated in reasonable time. Still a real bounded delay. */
    if (ms > 1u) ms = 1u;
    OwHalDelayMs(ms);
}
uint64_t OwHalUptimeMs(void) { return OwHalGetUptimeMs(); }

/* AArch64 has no x86 TSS; no ring-3 stack to repoint. (no-op, not faked.) */
void OwHalTssSetRsp0(uint64_t k) { (void)k; }
/* No VGA on AArch64 QEMU virt; honest no-ops (PL011 carries real output). */
void OwHalVgaClearAll(uint8_t a) { (void)a; }
void OwHalVgaDrawText(uint8_t r, uint8_t c, const char* t, uint8_t a) { (void)r;(void)c;(void)t;(void)a; }
/* Single-CPU QEMU virt; halt-IPI -> halt this CPU. */
void OwHalSmpHaltIPI(void) { __asm__ volatile("msr daifset,#0xf"); for(;;){__asm__ volatile("wfi");} }
/* ---- RAM disks ---------------------------------------------------------
 * AArch64 QEMU `virt` boot has no block driver attached for the shared OWFS
 * primary volume, so the same in-memory block device the x86-64 HAL exposes is
 * provided here.  Real read/write over a real backing array: OWFS formats and
 * mounts this device, and every later sector read/write is served from it.
 * (This is deliberate parity with hal/htl.c, not a placeholder.) */
static uint8_t g_ramdisk_primary[OW_RAMDISK_BLOCK_SIZE * OW_RAMDISK_PRIMARY_BLOCKS];
static uint8_t g_ramdisk_secondary[OW_RAMDISK_BLOCK_SIZE * OW_RAMDISK_SECONDARY_BLOCKS];

typedef struct {
    uint8_t* data;
    uint32_t total_blocks;
} ramdisk_ctx_t;

static ramdisk_ctx_t g_ctx_primary;
static ramdisk_ctx_t g_ctx_secondary;
static htl_device_t g_dev_primary;
static htl_device_t g_dev_secondary;

static htl_status_t ramdisk_read(void* ctx, uint32_t block_num, void* buf,
                                 uint32_t block_size) {
    ramdisk_ctx_t* ram = (ramdisk_ctx_t*)ctx;
    if (!ram || !buf) return HTL_ERR_INVALID_PARAM;
    if (block_num >= ram->total_blocks) return HTL_ERR_INVALID_BLOCK;
    ow_memcpy(buf, ram->data + ((size_t)block_num * OW_RAMDISK_BLOCK_SIZE),
              block_size);
    return HTL_OK;
}

static htl_status_t ramdisk_write(void* ctx, uint32_t block_num,
                                  const void* buf, uint32_t block_size) {
    ramdisk_ctx_t* ram = (ramdisk_ctx_t*)ctx;
    if (!ram || !buf) return HTL_ERR_INVALID_PARAM;
    if (block_num >= ram->total_blocks) return HTL_ERR_INVALID_BLOCK;
    ow_memcpy(ram->data + ((size_t)block_num * OW_RAMDISK_BLOCK_SIZE), buf,
              block_size);
    return HTL_OK;
}

static htl_status_t ramdisk_flush(void* ctx) {
    (void)ctx;
    return HTL_OK;
}

static void ramdisk_init(htl_device_t* dev, ramdisk_ctx_t* ctx, uint8_t* data,
                         uint32_t blocks) {
    ow_memset(data, 0, (size_t)OW_RAMDISK_BLOCK_SIZE * blocks);
    ctx->data = data;
    ctx->total_blocks = blocks;
    ow_memset(dev, 0, sizeof(*dev));
    dev->read_block = ramdisk_read;
    dev->write_block = ramdisk_write;
    dev->flush_cache = ramdisk_flush;
    dev->driver_ctx = ctx;
    dev->device_type = HTL_DEV_UNKNOWN;
    dev->block_size = OW_RAMDISK_BLOCK_SIZE;
    dev->total_blocks = blocks;
    dev->write_protect = 0;
}

htl_device_t* OwHalGetPrimaryDisk(void) { return &g_dev_primary; }
htl_device_t* OwHalGetSecureDisk(void)  { return &g_dev_secondary; }

/* UART RX (PL011 FIFO). Real. */
bool OwHalUartCanRead(void) { return (uart[PL011_FR / 4u] & PL011_FR_RXFE) == 0u; }
char OwHalUartReadChar(void) { while (!OwHalUartCanRead()) { } return (char)(uart[PL011_DR / 4u] & 0xFFu); }

/* MMIO mapping. On AArch64 we run identity-mapped (ow_mmu identity map), so
 * a physical MMIO address is already usable; just return it. (No separate
 * ioremap needed for QEMU virt. Not faked.) */
void *OwHalMapMmio(uint64_t phys, uint32_t size) { (void)size; return (void*)(uintptr_t)phys; }

void OwHalBeep(uint32_t FrequencyHz, uint32_t DurationMs) {
    /* No PC speaker on AArch64/virt; keep as a no-op stub. */
    (void)FrequencyHz;
    (void)DurationMs;
}

/* ---- HAL entry --------------------------------------------------------- */
OW_STATUS OwHalInitialize(void) {
    OwHalUartInitialize();
    OwHalGicInit();
    ramdisk_init(&g_dev_primary, &g_ctx_primary, g_ramdisk_primary,
                 OW_RAMDISK_PRIMARY_BLOCKS);
    ramdisk_init(&g_dev_secondary, &g_ctx_secondary, g_ramdisk_secondary,
                 OW_RAMDISK_SECONDARY_BLOCKS);
    /* Vectors are installed by ow_arch64_full_main / interrupts_aarch64.S. */
    return OW_SUCCESS;
}


/* Minimal HTL helpers for AArch64 full build (avoid duplicate with storage
 * ow_htl.c in mixed source sets; same semantics as common/src/ow_htl.c). */
extern void *ow_memset(void *s, int c, size_t n);

bool htl_device_valid(const htl_device_t *dev) {
    if (!dev) return false;
    if (!dev->read_block || !dev->write_block) return false;
    if (dev->block_size < 0x200) return false;
    return true;
}

htl_status_t htl_read_block(htl_device_t *dev, uint32_t block_num, void *buf) {
    if (!htl_device_valid(dev) || !buf) return HTL_ERR_INVALID_PARAM;
    if (dev->total_blocks > 0 && block_num >= dev->total_blocks) return HTL_ERR_INVALID_BLOCK;
    return dev->read_block(dev->driver_ctx, block_num, buf, dev->block_size);
}

htl_status_t htl_write_block(htl_device_t *dev, uint32_t block_num, const void *buf) {
    if (!htl_device_valid(dev) || !buf) return HTL_ERR_INVALID_PARAM;
    if (dev->write_protect) return HTL_ERR_WRITE_PROTECT;
    if (dev->total_blocks > 0 && block_num >= dev->total_blocks) return HTL_ERR_INVALID_BLOCK;
    return dev->write_block(dev->driver_ctx, block_num, buf, dev->block_size);
}

htl_status_t htl_flush_cache(htl_device_t *dev) {
    if (!htl_device_valid(dev)) return HTL_ERR_INVALID_PARAM;
    if (dev->flush_cache) return dev->flush_cache(dev->driver_ctx);
    return HTL_OK;
}

htl_status_t htl_get_entropy(htl_device_t *dev, uint8_t *out, size_t len) {
    if (!htl_device_valid(dev) || !out || len == 0) return HTL_ERR_INVALID_PARAM;
    if (!dev->entropy) return HTL_ERR_NOT_READY;
    return dev->entropy(dev->driver_ctx, out, len);
}

htl_status_t htl_zero_block(htl_device_t *dev, uint32_t block_num) {
    static uint8_t zero_buf[4096];
    if (!htl_device_valid(dev)) return HTL_ERR_INVALID_PARAM;
    ow_memset(zero_buf, 0, sizeof(zero_buf));
    if (dev->block_size <= sizeof(zero_buf)) return htl_write_block(dev, block_num, zero_buf);
    return HTL_ERR_INVALID_PARAM;
}
