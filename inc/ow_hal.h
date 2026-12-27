/* ow_hal.h - OpenWindows hardware translation layer (HAL) */
#ifndef OW_HAL_H
#define OW_HAL_H

#include "../inc/ow_types.h"
#include "../lib/ow_htl.h"
#include "ow_crash_msg.h"

#define OW_HAL_BLOCK_SIZE           0x1000U
#define OW_RAMDISK_BLOCK_SIZE       0x1000U
#define OW_RAMDISK_PRIMARY_BLOCKS   2048U
#define OW_RAMDISK_SECONDARY_BLOCKS 2048U
#define OW_HAL_RAMDISK_PRIMARY_BLOCKS   2048U
#define OW_HAL_RAMDISK_SECONDARY_BLOCKS 2048U

#define OW_HAL_MMIO_APIC            0xFEE00000ULL
#define OW_HAL_MMIO_UART            0xFE001000ULL
#define OW_HAL_MMIO_FB              0xFD000000ULL
#define OW_HAL_MMIO_FB_SIZE         (1024U * 768U * 4U)

#define OW_UART_COM1                0x3F8U

typedef struct _OW_HAL_MMIO {
    uint64_t    PhysicalAddress;
    uint64_t    VirtualAddress;
    uint32_t    Size;
    const char* DeviceName;
} OW_HAL_MMIO;

OW_STATUS    OwHalInitialize(void);
void         OwHalSetupUserMode(void);
void         OwHalTssSetRsp0(uint64_t KernelStackTop);

/* Set EFER.NXE so that the page-table No-Execute bit (PTE bit 63) is honoured.
 * MUST run before any NX mapping is created: while NXE is clear that bit is
 * reserved and any access through an entry setting it raises #PF with the
 * RSVD bit, so NX does not "fail open", it fails everything. */
void         OwHalEnableMemoryNx(void);
bool         OwHalMemoryNxEnabled(void);
void         OwHalMemSetUserAccessible(uint64_t VirtualAddress);
void         OwHalUartInitialize(void);
void         OwHalUartWriteChar(char c);
void         OwHalUartWriteString(const char* s);
bool         OwHalUartCanRead(void);
char         OwHalUartReadChar(void);
uint8_t      OwHalPortReadByte(uint16_t Port);
void         OwHalPortWriteByte(uint16_t Port, uint8_t Value);
void*        OwHalMapMmio(uint64_t Physical, uint32_t Size);
void         OwHalSmpHaltIPI(void);
htl_device_t* OwHalGetPrimaryDisk(void);
htl_device_t* OwHalGetSecureDisk(void);
/* Height, in text rows, of the pinned boot artwork drawn across the top of the
 * VGA screen.  vga_scroll() (hal/htl.c) never moves these rows, so the art
 * stays put for the whole session while the console log scrolls beneath it.
 * core/main.c::boot_logo() draws exactly this many lines; the two are held in
 * lockstep by a compile-time check there. */
#define OW_VGA_ART_ROWS 11U

void         OwHalVgaInitialize(void);
void         OwHalVgaWriteChar(char c);
void         OwHalVgaFlushLine(void);
void         OwHalVgaSetAttr(uint8_t Attr);
void         OwHalVgaSetEnabled(bool Enabled);
void         OwHalVgaClearAll(uint8_t Attr);
void         OwHalVgaDrawText(uint8_t Row, uint8_t Col, const char* Text,
                              uint8_t Attr);
void         OwHalCrashScreen(const char* Name, uint32_t Code);
void         OwHalCrashScreenState(const char* Name, uint32_t Code,
                                   ow_crash_recovery_status_t RecoveryStatus,
                                   ow_crash_recovery_status_t TelemetryStatus,
                                   bool ResetRequested, const void* Frame);
void         OwHalSetAutoReboot(bool Enable);
bool         OwHalGetAutoReboot(void);
void         OwHalSetKdump(bool Enable);
bool         OwHalGetKdump(void);
void         OwHalDelayMs(uint32_t ms);
void         OwHalBeep(uint32_t FrequencyHz, uint32_t DurationMs);
uint64_t     OwHalUptimeMs(void);
bool         OwHalKbdInitialize(void);
bool         OwHalKbdCanRead(void);
char         OwHalKbdReadChar(void);

/* Keyboard events for the SUAS-019 (STIM) text input model.  The HAL reports
 * physical key identity only; the keycode -> SUCS codepoint resolution is
 * SuperUnicode's job (see lib/ow_superunicode.c STIM layout).  Modifier and
 * action values mirror STIM_MOD_* / stim_action_t so the shell can forward
 * an event without translation.  Extended (E0-prefixed) keys carry the
 * 0x8000 flag in keycode. */
#define OW_KBD_MOD_SHIFT    0x0001u
#define OW_KBD_MOD_CTRL     0x0002u
#define OW_KBD_MOD_CAPS     0x0010u
#define OW_KBD_MOD_ALTGR    0x0040u
#define OW_KBD_ACT_PRESS    0u
#define OW_KBD_ACT_RELEASE  1u
#define OW_KBD_ACT_REPEAT   2u
typedef struct _OW_KBD_EVENT {
    uint32_t keycode;    /* PS/2 set-1 make code (| 0x8000 when extended) */
    uint16_t modifiers;  /* OW_KBD_MOD_* snapshot at the event            */
    uint8_t  action;     /* OW_KBD_ACT_*                                  */
} OW_KBD_EVENT;
bool         OwHalKbdReadEvent(OW_KBD_EVENT* Out);

/* Scancode set-1 tables.  These are the single source for the STIM layout
 * built in lib/ow_superunicode.c; OwHalKbdReadChar uses them too. */
extern const char OwHalKbdPlain[128];
extern const char OwHalKbdShift[128];
void         OwHalIdtInit(uint16_t KernelCodeSelector);
void         OwHalBootPaceMs(uint32_t ms);

#endif /* OW_HAL_H */
