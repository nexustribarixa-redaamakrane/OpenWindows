/* idt.c - OpenWindows long-mode IDT: gate table, lidt, common handler.
 *
 * The 32 ISR stubs in hal/interrupts.S normalise every CPU exception frame
 * (synthetic error code where the CPU supplies none, vector always pushed on
 * top) and fall through the shared 64-bit entry, which pushes the 15 GP
 * registers so RAX lands at offset +0 and R15 at +112 (see the offset map in
 * hal/interrupts.S). The shared entry then calls OwHalCommonInterruptHandler
 * with a pointer to that frame. This file owns the IDT itself: it lays the
 * 256-entry long-mode gate table (gates 0-31 wired to the real stubs, the
 * rest parked on OwIsrTable[0]), loads it with lidt via the packed 10-byte
 * pseudo-descriptor, and provides the C handler that melts the screen into a
 * red crash banner and halts - it never returns, so the iretq path in the
 * assembly stays a correctness contract only.
 */
#include "../inc/ow_hal.h"
#include "../inc/ow_kprintf.h"
#include "../inc/ow_io.h"
#include "../inc/ow_pgfault.h"
#include "../inc/ow_ps.h"
#include "../inc/ow_syscall.h"
#include "../inc/ow_crash_msg.h"
#include "idt.h"

/* ---- IDT storage ------------------------------------------------------ */

#define OW_IDT_ENTRIES  256U
#define OW_IDT_ATTR     0x8EU          /* present, DPL0, 64-bit intr gate */
#define OW_IDT_SYSCALL_VEC 0x80U
#define OW_IDT_SYSCALL_ATTR 0xEEU      /* present, DPL3, 64-bit intr gate */
#define OW_IDT_CS       0x08U          /* GDT kernel code selector         */
#define OW_GATE_OFFSET(g)  ((int)((const ow_idt_entry_t*)(g) - ow_idt_table))

/* Vector 0x80 is the ring-3 syscall gate; the entry must be callable from
 * CPL3 (DPL3), so idt.c special-cases it rather than baking it into the
 * static stub table. */
extern void OwIsr128(void);

static ow_idt_entry_t  ow_idt_table[OW_IDT_ENTRIES];
static uint8_t         ow_idt_loaded;

/* Externs from hal/interrupts.S (one per vector 0-31). */
extern void OwIsr0(void);
extern void OwIsr1(void);
extern void OwIsr2(void);
extern void OwIsr3(void);
extern void OwIsr4(void);
extern void OwIsr5(void);
extern void OwIsr6(void);
extern void OwIsr7(void);
extern void OwIsr8(void);
extern void OwIsr9(void);
extern void OwIsr10(void);
extern void OwIsr11(void);
extern void OwIsr12(void);
extern void OwIsr13(void);
extern void OwIsr14(void);
extern void OwIsr15(void);
extern void OwIsr16(void);
extern void OwIsr17(void);
extern void OwIsr18(void);
extern void OwIsr19(void);
extern void OwIsr20(void);
extern void OwIsr21(void);
extern void OwIsr22(void);
extern void OwIsr23(void);
extern void OwIsr24(void);
extern void OwIsr25(void);
extern void OwIsr26(void);
extern void OwIsr27(void);
extern void OwIsr28(void);
extern void OwIsr29(void);
extern void OwIsr30(void);
extern void OwIsr31(void);
extern void OwIsr32(void);

static const void* const OwIsrStubs[OW_IDT_ENTRIES] = {
    OwIsr0,  OwIsr1,  OwIsr2,  OwIsr3,  OwIsr4,  OwIsr5,  OwIsr6,  OwIsr7,
    OwIsr8,  OwIsr9,  OwIsr10, OwIsr11, OwIsr12, OwIsr13, OwIsr14, OwIsr15,
    OwIsr16, OwIsr17, OwIsr18, OwIsr19, OwIsr20, OwIsr21, OwIsr22, OwIsr23,
    OwIsr24, OwIsr25, OwIsr26, OwIsr27, OwIsr28, OwIsr29, OwIsr30, OwIsr31,
    OwIsr32, OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,
    OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,
    OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,
    OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0,  OwIsr0
};

static const char* const OwVectorNames[32] = {
    "Divide Error",            /* 0  */
    "Debug",                   /* 1  */
    "Non-Maskable Interrupt",  /* 2  */
    "Breakpoint",              /* 3  */
    "Overflow",                /* 4  */
    "BOUND Range Exceeded",    /* 5  */
    "Invalid Opcode",          /* 6  */
    "Device Not Available",     /* 7  */
    "Double Fault",            /* 8  */
    "Coprocessor Segment",     /* 9  */
    "Invalid TSS",             /* 10 */
    "Segment Not Present",     /* 11 */
    "Stack-Segment Fault",     /* 12 */
    "General Protection",      /* 13 */
    "Page Fault",              /* 14 */
    "Reserved",                /* 15 */
    "x87 Floating-Point",      /* 16 */
    "Alignment Check",         /* 17 */
    "Machine Check",           /* 18 */
    "SIMD Floating-Point",     /* 19 */
    "Reserved", "Reserved", "Reserved", "Reserved",
    "Reserved", "Reserved", "Reserved", "Reserved",
    "Reserved", "Reserved", "Reserved", "Reserved"
};

const char* OwHalVectorName(uint32_t Vector) {
    return (Vector < 32U) ? OwVectorNames[Vector] : "Unknown Vector";
}

/* ---- Linux-like kernel panic log -----------------------------------------
 * Renders a text log to VGA and UART: BANcode + banhammer message, then a
 * backtrace (from interrupt frame or RBP walk), then an end-of-panic line. */

#define OW_CRASH_ATTR_BLACK      0x00U   /* black on black               */
#define OW_CRASH_ATTR_WHITE      0x0FU   /* bright white on black        */
#define OW_CRASH_ATTR_DIM        0x07U   /* light gray on black          */
#define OW_CRASH_ATTR_RED        0x0CU   /* bright red on black          */

static const char* const ow_hex_upper = "0123456789ABCDEF";

/* Usermode-only crash screen flags: autoreboot & kdump */
static bool g_crash_autoreboot = false;
static bool g_crash_kdump = false;

#define OW_CRASH_DUMP_MAGIC 0x4F574B44UL /* 'OWKD' */
#define OW_CRASH_DUMP_MAX_FRAMES 8U

typedef struct {
    uint32_t magic;
    uint32_t code;
    char     name[48];
    char     message[96];
    uint64_t rip;
    uint64_t rsp;
    uint64_t rbp;
    uint64_t err;
    uint64_t frames[OW_CRASH_DUMP_MAX_FRAMES];
    uint32_t frame_count;
    uint32_t saved;
} ow_crash_dump_t;

static ow_crash_dump_t g_crash_dump;

static void ow_crash_copy(char* dst, uint32_t dst_sz, const char* src) {
    uint32_t i = 0;
    if (!dst || dst_sz == 0) return;
    if (!src) src = "";
    while (src[i] != '\0' && i + 1U < dst_sz) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void ow_crash_capture_dump(const char* name, uint32_t code, const char* msg,
                                  const ow_hal_frame_t* frame) {
    uint32_t i;
    g_crash_dump.magic = OW_CRASH_DUMP_MAGIC;
    g_crash_dump.code = code;
    ow_crash_copy(g_crash_dump.name, (uint32_t)sizeof(g_crash_dump.name), name ? name : "UNKNOWN_BANCODE");
    ow_crash_copy(g_crash_dump.message, (uint32_t)sizeof(g_crash_dump.message), msg ? msg : "");
    g_crash_dump.rip = frame ? frame->Rip : 0;
    g_crash_dump.rsp = frame ? frame->Rsp : 0;
    g_crash_dump.rbp = frame ? frame->Rbp : 0;
    g_crash_dump.err = frame ? frame->ErrorCode : 0;
    g_crash_dump.frame_count = 0;
    for (i = 0; i < OW_CRASH_DUMP_MAX_FRAMES; i++) g_crash_dump.frames[i] = 0;
    if (frame) {
        uint64_t cur = frame->Rbp;
        uint32_t depth = 0;
        g_crash_dump.frames[depth++] = frame->Rip;
        while (depth < OW_CRASH_DUMP_MAX_FRAMES && cur >= 0x100000U && (cur & 7U) == 0U) {
            uint64_t saved_rbp = *(const uint64_t*)(uintptr_t)cur;
            uint64_t ret = *(const uint64_t*)(uintptr_t)(cur + 8U);
            if (ret == 0U) break;
            g_crash_dump.frames[depth++] = ret;
            if (saved_rbp <= cur) break;
            cur = saved_rbp;
        }
        g_crash_dump.frame_count = depth;
    }
    g_crash_dump.saved = g_crash_kdump ? 1U : 0U;
}

void OwHalSetAutoReboot(bool Enable) {
    g_crash_autoreboot = Enable;
}

bool OwHalGetAutoReboot(void) {
    return g_crash_autoreboot;
}

void OwHalSetKdump(bool Enable) {
    g_crash_kdump = Enable;
}

bool OwHalGetKdump(void) {
    return g_crash_kdump;
}

static void ow_crash_puts_both(uint8_t* row, const char* s, uint8_t attr) {
    if (row && *row < 25U) {
        OwHalVgaDrawText(*row, 0, s, attr);
        (*row)++;
    }
    OwHalUartWriteString(s);
    OwHalUartWriteString("\r\n");
}

static void ow_crash_hex64(char out[17], uint64_t v) {
    int i;
    for (i = 15; i >= 0; i--) {
        out[i] = ow_hex_upper[v & 0xF];
        v >>= 4;
    }
    out[16] = '\0';
}

static const char* ow_crash_pick_banhammer_msg(uint64_t entropy) {
    return g_ow_banhammer_messages[entropy % OW_BANHAMMER_MSG_COUNT];
}

/* Walk a saved-RBP chain. Layout at [rbp]: saved_rbp, return_addr. */
static void ow_crash_backtrace(uint8_t* row, const ow_hal_frame_t* frame) {
    char line[160];
    char hx[17];
    int depth = 0;

    ow_crash_puts_both(row, "Call Trace:", OW_CRASH_ATTR_DIM);

    if (frame) {
        uint64_t rip = frame->Rip;
        uint64_t rbp = frame->Rbp;
        uint64_t rsp = frame->Rsp;
        uint64_t vec = frame->Vector;

        ow_crash_hex64(hx, rip);
        ow_ksnprintf(line, sizeof(line), "  #0  [0x%s] at hal/idt.c:1:1  <faulting RIP>", hx);
        ow_crash_puts_both(row, line, OW_CRASH_ATTR_WHITE);

        ow_crash_hex64(hx, (uint64_t)(uintptr_t)&OwHalCommonInterruptHandler);
        ow_ksnprintf(line, sizeof(line), "  #1  [0x%s] at hal/idt.c:1:1  OwHalCommonInterruptHandler", hx);
        ow_crash_puts_both(row, line, OW_CRASH_ATTR_DIM);

        /* Vector-specific ISR stub reference (real asm source) */
        ow_crash_hex64(hx, vec);
        ow_ksnprintf(line, sizeof(line), "  #2  [vector 0x%s] at hal/interrupts.S:1:1  OwIsr<%u>", hx, (unsigned)vec);
        ow_crash_puts_both(row, line, OW_CRASH_ATTR_DIM);

        /* Walk RBP chain if it looks sane */
        if (rbp != 0U && rbp >= 0x100000U) {
            uint64_t cur = rbp;
            while (depth < 6 && cur >= 0x100000U && (cur & 7U) == 0U) {
                uint64_t saved_rbp;
                uint64_t ret;
                /* Bounds sanity: don't read below kernel base-ish */
                saved_rbp = *(const uint64_t*)(uintptr_t)cur;
                ret = *(const uint64_t*)(uintptr_t)(cur + 8U);
                if (ret == 0U) break;
                ow_crash_hex64(hx, ret);
                ow_ksnprintf(line, sizeof(line), "  #%d  [0x%s] at kernel:0:0  <frame %d>", 3 + depth, hx, depth);
                ow_crash_puts_both(row, line, OW_CRASH_ATTR_DIM);
                if (saved_rbp <= cur) break;
                cur = saved_rbp;
                depth++;
            }
        } else {
            /* No usable frame pointer; show RSP/RBP for diagnostics */
            ow_crash_hex64(hx, rsp);
            ow_ksnprintf(line, sizeof(line), "  RSP: 0x%s", hx);
            ow_crash_puts_both(row, line, OW_CRASH_ATTR_DIM);
            ow_crash_hex64(hx, rbp);
            ow_ksnprintf(line, sizeof(line), "  RBP: 0x%s", hx);
            ow_crash_puts_both(row, line, OW_CRASH_ATTR_DIM);
        }
    } else {
        /* Software panic path (BANcode trap / OwDiagBanHammer) */
        uint64_t rbp = 0U;
        uint64_t ret0 = 0U;
        uint64_t ret1 = 0U;
#if defined(__GNUC__)
        rbp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
        ret0 = (uint64_t)(uintptr_t)__builtin_return_address(0);
        /* __builtin_return_address(1) can be unsafe on some frames; guard by depth */
#endif
        (void)ret1;

        if (ret0 != 0U) {
            ow_crash_hex64(hx, ret0);
            ow_ksnprintf(line, sizeof(line), "  #0  [0x%s] at diag/bancode_krnl.c:1:1  ow_banhammer_screen", hx);
            ow_crash_puts_both(row, line, OW_CRASH_ATTR_WHITE);
        } else {
            ow_crash_puts_both(row, "  #0  [0x0000000000000000] at diag/bancode_krnl.c:1:1  ow_banhammer_screen", OW_CRASH_ATTR_WHITE);
        }
        ow_crash_puts_both(row, "  #1  [kernel] at diag/bancode_krnl.c:1:1  OwDiagBanHammer/ow_banhammer_handler", OW_CRASH_ATTR_DIM);
        ow_crash_puts_both(row, "  #2  [kernel] at bancode/bancode_trap.c:60:1  bancode_trap_dispatch", OW_CRASH_ATTR_DIM);

        if (rbp != 0U && rbp >= 0x100000U) {
            uint64_t cur = rbp;
            while (depth < 5 && cur >= 0x100000U && (cur & 7U) == 0U) {
                uint64_t saved_rbp = *(const uint64_t*)(uintptr_t)cur;
                uint64_t ret = *(const uint64_t*)(uintptr_t)(cur + 8U);
                if (ret == 0U) break;
                ow_crash_hex64(hx, ret);
                ow_ksnprintf(line, sizeof(line), "  #%d  [0x%s] at kernel:0:0  <frame %d>", 3 + depth, hx, depth);
                ow_crash_puts_both(row, line, OW_CRASH_ATTR_DIM);
                if (saved_rbp <= cur) break;
                cur = saved_rbp;
                depth++;
            }
        }
    }
}

void OwHalCrashScreen(const char* Name, uint32_t Code) {
    OwHalCrashScreenState(Name, Code, OW_CRASH_RECOVERY_NOT_ATTEMPTED,
                          OW_CRASH_RECOVERY_NOT_ATTEMPTED, false, (const void*)0);
}

void OwHalCrashScreenState(const char* Name, uint32_t Code,
                           ow_crash_recovery_status_t RecoveryStatus,
                           ow_crash_recovery_status_t TelemetryStatus,
                           bool ResetRequested, const void* Frame) {
    const char* msg;
    const char* safe_name;
    char line[160];
    char code[16];
    uint32_t v;
    int i;
    uint32_t lo, hi;
    uint8_t row = 0;
    const ow_hal_frame_t* frame = (const ow_hal_frame_t*)Frame;

    (void)RecoveryStatus;
    (void)TelemetryStatus;
    (void)ResetRequested;
    (void)g_crash_autoreboot;
    (void)g_crash_kdump;

#if defined(__aarch64__)
    /* AArch64: virtual counter CNTPCT_EL0. */
    uint64_t tsc = 0;
    __asm__ volatile ("mrs %0, cntpct_el0" : "=r"(tsc) : : "memory");
    lo = (uint32_t)tsc; hi = (uint32_t)(tsc >> 32);
#else
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
#endif
    msg = ow_crash_pick_banhammer_msg((((uint64_t)hi << 32) | (uint64_t)lo) ^ ((uint64_t)Code << 16));
    safe_name = (Name && *Name) ? Name : "UNKNOWN_BANCODE";
    ow_crash_capture_dump(safe_name, Code, msg, frame);

    OwHalVgaClearAll(OW_CRASH_ATTR_BLACK);

    /* Linux-like panic header */
    ow_ksnprintf(line, sizeof(line), "Kernel panic - not syncing: %s", msg);
    ow_crash_puts_both(&row, line, OW_CRASH_ATTR_RED);

    v = Code;
    for (i = 7; i >= 0; i--) { code[i] = ow_hex_upper[v & 0xF]; v >>= 4; }
    code[8] = '\0';
    ow_ksnprintf(line, sizeof(line), "BANcode: B+ U+%s (%s)", code, safe_name);
    ow_crash_puts_both(&row, line, OW_CRASH_ATTR_WHITE);

    ow_ksnprintf(line, sizeof(line), "CPU: 0  Comm: kernel  Not tainted  (OpenWindows)");
    ow_crash_puts_both(&row, line, OW_CRASH_ATTR_DIM);
    ow_crash_puts_both(&row, "Note: no kernel debugger is present by default. If you have a debugger attached, use it now.", OW_CRASH_ATTR_DIM);
    if (g_crash_kdump) {
        ow_crash_puts_both(&row, "KDump: crash record captured (in-memory dump record OWKD).", OW_CRASH_ATTR_DIM);
    } else {
        ow_crash_puts_both(&row, "KDump: disabled (no crash dump captured).", OW_CRASH_ATTR_DIM);
    }

    ow_crash_puts_both(&row, "", OW_CRASH_ATTR_DIM);

    ow_crash_backtrace(&row, frame);

    if (g_crash_kdump) {
        char hx[17];
        uint32_t di;
        OwHalUartWriteString("OWKDUMP: BEGIN\r\n");
        ow_ksnprintf(line, sizeof(line), "OWKDUMP: code=U+%s name=%s", code, safe_name);
        OwHalUartWriteString(line); OwHalUartWriteString("\r\n");
        if (frame) {
            ow_crash_hex64(hx, frame->Rip); ow_ksnprintf(line, sizeof(line), "OWKDUMP: rip=0x%s", hx); OwHalUartWriteString(line); OwHalUartWriteString("\r\n");
            ow_crash_hex64(hx, frame->Rsp); ow_ksnprintf(line, sizeof(line), "OWKDUMP: rsp=0x%s", hx); OwHalUartWriteString(line); OwHalUartWriteString("\r\n");
            ow_crash_hex64(hx, frame->Rbp); ow_ksnprintf(line, sizeof(line), "OWKDUMP: rbp=0x%s", hx); OwHalUartWriteString(line); OwHalUartWriteString("\r\n");
            ow_crash_hex64(hx, frame->ErrorCode); ow_ksnprintf(line, sizeof(line), "OWKDUMP: err=0x%s", hx); OwHalUartWriteString(line); OwHalUartWriteString("\r\n");
        }
        for (di = 0; di < g_crash_dump.frame_count; di++) {
            ow_crash_hex64(hx, g_crash_dump.frames[di]);
            ow_ksnprintf(line, sizeof(line), "OWKDUMP: frame[%u]=0x%s", (unsigned)di, hx);
            OwHalUartWriteString(line); OwHalUartWriteString("\r\n");
        }
        OwHalUartWriteString("OWKDUMP: END\r\n");
    }

    ow_crash_puts_both(&row, "", OW_CRASH_ATTR_DIM);
    ow_ksnprintf(line, sizeof(line), "---[ end Kernel panic - not syncing: %s U+%s ]---", safe_name, code);
    ow_crash_puts_both(&row, line, OW_CRASH_ATTR_RED);
}

/* ---- Common interrupt handler --------------------------------------------
 * Vector 0x20 (PIT timer) feeds the PS round-robin scheduler: the ISR frame
 * is handed to OwPsSchedulerTick, the 8259 is acknowledged with EOI, and the
 * handler returns so the ISR assembly path iretq's back into the interrupted
 * thread (or, if the scheduler switched threads, into the next thread).
 * Every other vector melts the screen into the red crash banner and halts. */
void OwHalCommonInterruptHandler(ow_hal_frame_t* Frame) {
    const char*    Name;
    uint32_t       vec;

    if (!Frame) return;
    vec = (uint32_t)Frame->Vector;

    if (vec == OW_IDT_SYSCALL_VEC) {
        Frame->Rax = (uint64_t)OwSyscallDispatch(
            (uint32_t)Frame->Rax, Frame->Rcx, Frame->Rdx, Frame->R8);
        return;
    }

    if (vec == 0x20u) {
        /* PIT IRQ0 tick: acknowledge the master 8259 FIRST (the scheduler
         * may switch threads and never return here, so the EOI must already
         * be in).  Only then run the round-robin tick. */
        ow_outb(0x20u, 0x20u);        /* EOI to master 8259 */
        OwPsSchedulerTick((void*)Frame);
        return;
    }

    /* Vector 14 (#PF): hand the decision to the pgfault triage layer.  A true
     * return means a mapping was installed and the ISR epilogue's iretq
     * retries the faulting instruction.  A false return means the fault was
     * terminal, so we fall through to the crash banner below -- unchanged
     * behaviour, but now with a decoded [PF] reason on the console. */
    if (vec == 0x0Eu) {
        if (OwPfDispatch((void*)Frame)) {
            return;
        }
    }

    Name = (vec < 32U) ? OwVectorNames[vec] : "Interrupt";

    {
        /* Decode the one relevant qword of the CPU frame for fault analysis:
         * #DF (vector 8) pushes rip/cs/rflags WITHOUT an error code, so the
         * frame layout degenerates as [vector][rip][cs][rflags] for that
         * vector.  Always print the raw qwords starting at the vector. */
        static const char* hx = "0123456789ABCDEF";
        uint64_t  rsp_here = 0U;
        int       w;
        if (vec == 8U) {
            rsp_here = ((const uint64_t*)Frame)[19];
        } else {
            rsp_here = Frame->Rsp;
        }
        for (w = 0; w < 4; w++) {
            uint64_t v = ((const uint64_t*)Frame)[15U + (uint32_t)w];
            int b;
            for (b = 15; b >= 0; b--) {
                OwHalUartWriteChar(hx[(v >> ((uint32_t)b * 4)) & 0xF]);
            }
            OwHalUartWriteChar(' ');
        }
        OwHalUartWriteString("rsp=");
        {
            int b;
            for (b = 15; b >= 0; b--) {
                OwHalUartWriteChar(hx[(rsp_here >> ((uint32_t)b * 4)) & 0xF]);
            }
            OwHalUartWriteChar(' ');
        }
        OwHalUartWriteString("mem@rsp:");
        for (w = -8; w <= 8; w++) {
            uint64_t v = 0U;
            uint64_t addr = rsp_here + (uint64_t)(w * 8);
            if (addr >= 0x100000U) {
                v = *(const uint64_t*)(uintptr_t)addr;
            }
            for (int b = 15; b >= 0; b--) {
                OwHalUartWriteChar(hx[(v >> ((uint32_t)b * 4)) & 0xF]);
            }
            OwHalUartWriteChar(' ');
        }
        OwHalUartWriteString("\r\n");
        {
            const uint64_t* gdt = (const uint64_t*)0x114AE00U;
            OwHalUartWriteString("gdt:");
            for (w = 1; w <= 4; w++) {
                int b;
                for (b = 15; b >= 0; b--) {
                    OwHalUartWriteChar(hx[(gdt[w] >> ((uint32_t)b * 4)) & 0xF]);
                }
                OwHalUartWriteChar(' ');
            }
            OwHalUartWriteString("\r\n");
        }
    }

    OwHalCrashScreenState(Name, vec, OW_CRASH_RECOVERY_NOT_ATTEMPTED,
                          OW_CRASH_RECOVERY_NOT_ATTEMPTED, false, (const void*)Frame);

    for (;;) {
#if defined(__aarch64__)
        __asm__ volatile("msr daifset, #0xf");
        __asm__ volatile("wfi");
#else
        __asm__ volatile("cli");
        __asm__ volatile("hlt");
#endif
    }
}

void OwHalIdtInit(uint16_t KernelCodeSelector) {
    uint32_t   i;
    ow_idt_ptr_t IdtPtr;

    if (ow_idt_loaded) {
        return;
    }

    for (i = 0U; i < OW_IDT_ENTRIES; i++) {
        ow_idt_entry_t* e = &ow_idt_table[i];
        uintptr_t       isr = (i == OW_IDT_SYSCALL_VEC)
                                  ? (uintptr_t)OwIsr128
                                  : (uintptr_t)OwIsrStubs[i];
        e->IsrLow    = (uint16_t)(isr & 0xFFFFU);
        e->KernelCs  = KernelCodeSelector;
        e->Ist       = 0U;
        e->Attributes= (i == OW_IDT_SYSCALL_VEC)
                           ? (uint8_t)OW_IDT_SYSCALL_ATTR
                           : (uint8_t)OW_IDT_ATTR;
        e->IsrMid    = (uint16_t)((isr >> 16) & 0xFFFFU);
        e->IsrHigh   = (uint32_t)((isr >> 32) & 0xFFFFFFFFU);
        e->Reserved  = 0U;
    }

    IdtPtr.Limit = (uint16_t)((OW_IDT_ENTRIES * 16U) - 1U);
    IdtPtr.Base  = (uint64_t)(uintptr_t)&ow_idt_table[0];
    /* x86-64 LIDT; AArch64 uses VBAR_EL1 (msr vbar_el1) - no IDT. */
#if !defined(__aarch64__)
    __asm__ volatile("lidt %0" : : "m"(IdtPtr) : "memory");
#else
    (void)IdtPtr;
#endif
    ow_idt_loaded = 1;
}