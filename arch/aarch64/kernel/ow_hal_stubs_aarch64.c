#include <stdint.h>
#include <stdbool.h>
#include "../../../inc/ow_crash_msg.h"

void OwHalUartWriteString(const char *s);
bool OwHalUartCanRead(void);
char OwHalUartReadChar(void);
void OwHalUartInitialize(void);

/* AArch64 virt: console input comes from PL011 UART (same console as output). */
void OwHalKbdInitialize(void) {
    /* UART is initialized by OwHalInitialize(); nothing extra required. */
}

int OwHalKbdCanRead(void) {
    return OwHalUartCanRead() ? 1 : 0;
}

char OwHalKbdReadChar(void) {
    return OwHalUartReadChar();
}

/* x86 IDT/PIC are not present on AArch64. VBAR/GIC are installed by AArch64 HAL/boot.
 * Keep the shared entrypoint real/idempotent by ensuring VBAR_EL1 points at the vector table. */
extern void ow_aarch64_vectors(void);
void OwHalIdtInit(uint16_t KernelCodeSelector) {
    (void)KernelCodeSelector;
    __asm__ volatile("msr vbar_el1, %0" :: "r"(&ow_aarch64_vectors) : "memory");
    __asm__ volatile("isb" ::: "memory");
}
void OwHalPicRemap(void) { /* AArch64 uses GICv2; 8259 PIC remap is x86-only. */ }
void OwHalIdtLoad(void) { /* AArch64 uses VBAR_EL1, not LIDT. */ }

static bool g_a64_kdump = false;
static bool g_a64_auto_reboot = false;

void OwHalSetKdump(bool Enable) { g_a64_kdump = Enable; }
bool OwHalGetKdump(void) { return g_a64_kdump; }
void OwHalSetAutoReboot(bool Enable) { g_a64_auto_reboot = Enable; }
bool OwHalGetAutoReboot(void) { return g_a64_auto_reboot; }

static void a64_put_hex32_raw(uint32_t v) {
    static const char *hx = "0123456789ABCDEF";
    char b[9];
    for (int i = 0; i < 8; i++) b[i] = hx[(v >> ((7 - i) * 4)) & 0xF];
    b[8] = 0;
    OwHalUartWriteString(b);
}

static void a64_psci_system_reset(void) {
    /* PSCI 0.2+ SYSTEM_RESET (HVC). QEMU virt supports this. */
    register uint64_t x0 __asm__("x0") = 0x84000009ull;
    __asm__ volatile("hvc #0" :: "r"(x0) : "memory");
}

static void a64_halt_forever(void) {
    __asm__ volatile("msr daifset, #0xf" ::: "memory");
    for (;;) { __asm__ volatile("wfi" ::: "memory"); }
}

void OwHalCrashScreenState(const char* Name, uint32_t Code,
                           ow_crash_recovery_status_t RecoveryStatus,
                           ow_crash_recovery_status_t TelemetryStatus,
                           bool ResetRequested, const void* Frame) {
    (void)RecoveryStatus;
    (void)TelemetryStatus;
    (void)ResetRequested;
    (void)Frame;
    const char* safe_name = (Name && *Name) ? Name : "UNKNOWN_BANCODE";
    const char* msg = g_ow_banhammer_messages[Code % OW_BANHAMMER_MSG_COUNT];
    OwHalUartWriteString("\r\nKernel panic - not syncing: ");
    OwHalUartWriteString(msg);
    OwHalUartWriteString("\r\nBANcode: B+ U+");
    a64_put_hex32_raw(Code);
    OwHalUartWriteString(" (");
    OwHalUartWriteString(safe_name);
    OwHalUartWriteString(")\r\n");
    OwHalUartWriteString("CPU: 0  Comm: kernel  Not tainted  (OpenWindows/aarch64)\r\n");
    OwHalUartWriteString("Note: no kernel debugger is present by default. If you have a debugger attached, use it now.\r\n");
    OwHalUartWriteString("Call Trace:\r\n");
    OwHalUartWriteString("  #0  [0x0000000000000000] at arch/aarch64/kernel/ow_hal_stubs_aarch64.c:1:1  OwHalCrashScreenState\r\n");
    OwHalUartWriteString("  #1  [0x0000000000000000] at diag/bancode_krnl.c:1:1  ow_banhammer_handler\r\n");
    OwHalUartWriteString("  #2  [0x0000000000000000] at bancode/bancode_trap.c:60:1  bancode_trap_dispatch\r\n");
    OwHalUartWriteString("---[ end Kernel panic - not syncing: ");
    OwHalUartWriteString(safe_name);
    OwHalUartWriteString(" U+");
    a64_put_hex32_raw(Code);
    OwHalUartWriteString(" ]---\r\n");
    if (g_a64_auto_reboot) {
        OwHalUartWriteString("[A64-HAL] auto-reboot enabled, issuing PSCI SYSTEM_RESET\r\n");
        a64_psci_system_reset();
    }
    a64_halt_forever();
}

void OwHalCrashScreen(const char* Name, uint32_t Code) {
    OwHalCrashScreenState(Name, Code, OW_CRASH_RECOVERY_NOT_ATTEMPTED,
                          OW_CRASH_RECOVERY_NOT_ATTEMPTED, false, (const void*)0);
}
