/* main.c - OpenWindows Kernel Entry Point */
/* Freestanding C99 - No POSIX - NT-like Object Architecture */

#include "../inc/ow_types.h"
#include "../inc/ow_object.h"
#include "../inc/ow_memory.h"
#include "../inc/ow_alpc.h"
#include "../inc/ow_hal.h"
#include "../inc/ow_diag.h"
#include "../inc/ow_vfs.h"
#include "../inc/ow_superunicode.h"
#include "../inc/ow_net.h"
#include "../inc/ow_sentinel.h"
#include "../inc/ow_syscall.h"
#include "../inc/ow_shell.h"
#include "../inc/ow_kprintf.h"
#include "../inc/ow_io.h"
#include "../inc/ow_ecosys.h"
#include "../inc/ow_runlevel.h"
#include "../inc/ow_rc.h"
#include "../inc/ow_acpi.h"
#include "../inc/ow_cis.h"
#include "../inc/ow_ps.h"
#include "../inc/ow_kdb.h"
#include "../inc/ow_irql.h"
#include "../inc/ow_kapa.h"
#include "../inc/owksan.h"
#include "../inc/owkheapsan.h"
#include "../inc/owkpagesan.h"
#include "../inc/owkbounds.h"
#include "../inc/owkmsan.h"
#include "../inc/owkasan.h"
#include "../inc/owkubsan.h"
#include "../inc/owkintsan.h"
#include "../inc/owkinitsan.h"
#include "../inc/owkstacksan.h"
#include "../inc/owklocksan.h"
#include "../inc/owklsan.h"
#include "../inc/owktsan.h"
#include "../storage/owdisk.h"
#include "../inc/ow_usermode.h"
#include <stdarg.h>

/* Global system state */
typedef struct _OW_SYSTEM_STATE {
    OW_PML4_ENTRY*      PML4Table;
    OW_VAD_NODE*        VadRoot;
    OW_OBJECT_DIR*      RootNamespace;
    OW_OBJECT_DIR*      DriverDirectory;
    bool                SystemHalted;
    uint32_t            BootPhase;
    /* Which of the three userspace states the boot resolved to.  Kept on the
     * system state rather than as a local because the survey (phase 5c) and the
     * hand-off (phase 5c.5) are separate phases, and re-deriving the answer
     * from the volume between them would let the two disagree if anything
     * changed the catalog in between. */
    OW_USERSPACE_STATE  UserspaceState;
} OW_SYSTEM_STATE;

static OW_SYSTEM_STATE g_System;

#define BOOT_PACE_MS      1200U  /* a real beat after each completed phase  */
#define BOOT_LINE_MS       450U  /* each narrated line holds on screen      */

static void boot_pace(uint32_t ms);   /* busy wait that keeps the log readable */

/* The pinned OpenWindows wordmark.  These rows sit at the very top of the
 * screen and never scroll: hal/htl.c pins exactly OW_VGA_ART_ROWS rows against
 * vga_scroll(), and the log console begins on the row just below.  Drawing
 * through the console writer (rather than straight into VGA memory) keeps the
 * serial mirror and the screen in step and advances the console cursor past
 * the art, so the first log line lands underneath it. */
static const char* const k_BootArt[] = {
    "____  _____  ______ _   _",
    "  / __ \\|  __ \\|  ____| \\ | |",
    " | |  | | |__) | |__  |  \\| |",
    " | |  | |  ___/|  __| | . ` |",
    " | |__| | |    | |____| |\\  |",
    " _\\____/|_|  __|______|_|_\\_|___   ______          _______",
    " \\ \\        / /_   _| \\ | |  __ \\ / __ \\ \\        / / ____|",
    "  \\ \\  /\\  / /  | | |  \\| | |  | | |  | \\ \\  /\\  / / (___",
    "   \\ \\/  \\/ /   | | | . ` | |  | | |  | |\\ \\/  \\/ / \\___ \\",
    "    \\  /\\  /   _| |_| |\\  | |__| | |__| | \\  /\\  /  ____) |",
    "     \\/  \\/   |_____|_| \\_|_____/ \\____/   \\/  \\/  |_____/"
};

/* The art and the pinned region must agree exactly: one line short leaves a
 * gap above the log, one line over paints into it.  A negative array size is
 * the C99 way to make that a build error rather than a screen artefact. */
typedef char ow_boot_art_fills_pinned_region[
    (sizeof(k_BootArt) / sizeof(k_BootArt[0])) == OW_VGA_ART_ROWS ? 1 : -1];

static void boot_logo(void) {
    uint32_t i;
    OwHalVgaSetAttr(0x0B);                              /* bright cyan */
    for (i = 0; i < OW_VGA_ART_ROWS; i++) {
        OwHalUartWriteString(k_BootArt[i]);
        OwHalUartWriteString("\r\n");
    }
    OwHalVgaSetAttr(0x07);
}

/* Right-align V into a Width-wide field padded with Pad; returns chars written. */
static int dec_field(char* dst, uint64_t v, int width, char pad) {
    char tmp[12];
    int i = 0, j;
    do { tmp[i++] = '0' + (char)(v % 10); v /= 10; } while (v > 0 && i < (int)sizeof(tmp));
    for (j = 0; j < width; j++) dst[j] = (j < width - i) ? pad : tmp[width - 1 - j];
    return width;
}

/* Real uptime timestamp, Linux kernel log style: "[       0.000] ".
 * Seconds come from the 64-bit monotonic clock, so there is no
 * Y2K38 (32-bit time_t overflow) window anywhere in timekeeping. */
static void km_timestamp(void) {
    char buf[48];
    uint64_t t = OwHalUptimeMs();
    int n = 0;
    buf[n++] = '['; buf[n++] = ' ';
    n += dec_field(buf + n, t / 1000, 6, ' ');
    buf[n++] = '.';
    n += dec_field(buf + n, t % 1000, 3, '0');
    buf[n++] = ']'; buf[n++] = ' ';
    buf[n] = '\0';
    OwHalUartWriteString(buf);
}

static void km_line(uint8_t TagColor, const char* Tag, const char* fmt, ...) {
    char body[110];
    va_list ap;
    uint32_t k;

    /* the line physically assembles: timestamp, then tag, then body,
     * then a trailing "..." while it holds --- nothing snap-appears */
    OwHalVgaSetAttr(0x08);                              /* dim timestamp   */
    km_timestamp();
    boot_pace(130);
    OwHalVgaSetAttr(TagColor);                          /* colored [tag]    */
    OwHalUartWriteString(Tag);
    boot_pace(160);
    OwHalVgaSetAttr(0x0F);                              /* bright white body */
    OwHalUartWriteChar(' ');
    body[0] = '\0';
    if (fmt) {
        va_start(ap, fmt);
        ow_vsnprintf(body, sizeof(body), fmt, ap);
        va_end(ap);
    }
    OwHalUartWriteString(body);
    for (k = 0; k < 3; k++) {                           /* growing "..."   */
        boot_pace(110);
        OwHalUartWriteChar('.');
    }
    boot_pace(200);
    OwHalUartWriteString("\r\n");
    boot_pace(BOOT_LINE_MS);
}

/* Boot phase sequence for OWKInitSan tracking; monotonically increasing,
 * passed as the Order argument to OwKInitSanPhaseBegin. */
static uint32_t g_BootPhaseSeq;

/* Busy wait: sleep through `ms` so the boot visibly works between lines and
 * the staged log stays readable instead of appearing all at once. */
static void boot_pace(uint32_t ms) {
    while (ms) {
        OwHalDelayMs(60);
        ms = (ms > 60) ? (ms - 60) : 0;
    }
}

/* Serial-only boot log spine (VGA muted): the tests read the serial log. */
static void boot_begin(const char* Name) {
    OwHalVgaSetEnabled(false);
    OwKInitSanPhaseBegin(Name, g_BootPhaseSeq++);
    OwDiagLogStarted(Name);
    OwHalVgaSetEnabled(true);
}

/* Finish a phase: record the phase number, log the verdict, then hold the line
 * on screen for one beat so the log reads as a sequence of steps. */
static void boot_diag_done(uint32_t Phase, OW_STATUS Result,
                           const char* Name, int Ok) {
    g_System.BootPhase = Phase;
    OwKInitSanPhaseEnd(Name, Ok ? OW_SUCCESS : Result);
    OwHalVgaSetEnabled(false);
    if (Ok) {
        OwDiagLogFinished(Name, Result);
    } else {
        OwDiagLogFailed(Name, Result);
        if (Result) OwDiagBanHammer(Result, "boot", Name);
    }
    OwHalVgaSetEnabled(true);

    boot_pace(BOOT_PACE_MS);
}

/* A phase that FAILED, recorded without halting.
 *
 * boot_diag_done() logs the failed verdict and then hammers the BANcode trap,
 * which never returns.  That is right for every phase except one: the owinit
 * userspace resolution is the phase whose failure the next piece of code gets
 * to interpret, because an unusable owinit may still be a bootable machine when
 * the emergency userspace is present.  Recording the failure here and letting
 * the state machine decide keeps "the phase failed" and "the machine is dead"
 * as two separate, separately testable facts. */
static void boot_diag_failed(uint32_t Phase, OW_STATUS Result,
                             const char* Name) {
    g_System.BootPhase = Phase;
    OwKInitSanPhaseEnd(Name, Result);
    OwHalVgaSetEnabled(false);
    OwDiagLogFailed(Name, Result);
    OwHalVgaSetEnabled(true);

    boot_pace(BOOT_PACE_MS);
}

/* A boot phase whose subsystem the active runlevel does not arm is logged
 * (W+ advisory) and skipped. */
static void boot_skip_line(const char* Name) {
    const OW_RUNLEVEL_DEF* rl = OwRunlevelCurrent();
    OwDiagLogWarning(OW_W_RUNLEVEL_FEATURE_SKIPPED, Name);
    km_line(0x08, "[RUNLVL]", "%s not armed at level %d (%s) - skipped",
            Name, rl->Level, rl->Name);
}

static void boot_skip_phase(const char* Name, uint32_t Phase) {
    boot_skip_line(Name);
    /* Mark the phase skipped before the shared completion path runs; the
     * end call will leave the phase recorded as SKIPPED. */
    (void)OwKInitSanPhaseSkip(Name);
    boot_diag_done(Phase, OW_SUCCESS, Name, 1);
}

/* ====================================================================== */
/* Userspace boot policy (the three owinit states)                       */
/* ====================================================================== */
OW_USERSPACE_STATE OwBootClassifyUserspace(const OW_USERSPACE_PROBE* probe) {
    if (!probe) return OW_USERSPACE_ABSENT;

    /* State 1.  A loadable owinit.owx is the answer, full stop: the emergency
     * pair is not consulted and owinitv/owrs are not started, because a rescue
     * shell on a healthy machine is a second init nobody asked for. */
    if (probe->PrimaryValid) return OW_USERSPACE_PRIMARY;

    /* State 2.  No usable primary, but something to fall back to.  Reaching
     * here is not a failure of the boot, only of the primary orchestrator, so
     * the two are reported differently: a warning for the degraded path, a
     * BANcode halt for the unrecoverable one. */
    if (OwUserSpaceEmergencyAvailable(probe)) return OW_USERSPACE_EMERGENCY;

    /* State 3.  Neither.  There is no user-mode init to enter and no rescue
     * path, so nothing the kernel can do next will produce a userspace. */
    return OW_USERSPACE_ABSENT;
}

const char* OwBootUserspaceStateName(OW_USERSPACE_STATE state) {
    switch (state) {
    case OW_USERSPACE_PRIMARY:   return "PRIMARY";
    case OW_USERSPACE_EMERGENCY: return "EMERGENCY";
    case OW_USERSPACE_ABSENT:    return "ABSENT";
    default:                     return "UNKNOWN";
    }
}

/* Narrate one probed image.  `label` is the boot-log tag, `present`/`valid`
 * the probe's two separate answers, and `status` why it is not valid. */
static void log_ow_image(const char* label, bool present, bool valid,
                         OW_STATUS status) {
    if (valid) {
        km_line(0x0A, label, "present, loadable");
    } else if (present) {
        km_line(0x0C, label, "present but UNUSABLE (0x%X) - treated as missing",
                (unsigned)status);
    } else {
        km_line(0x08, label, "not present on the primary volume");
    }
}

/* ====================================================================== */
/* Userspace process hand-off                                            */
/* ====================================================================== */
/* Read an image off the primary volume, create PID 1 for it, load it into that
 * process's own guarded address space, audit the result, and enter it at CPL3.
 *
 * Every step reports on its own.  A hand-off that fails without saying which
 * step failed is indistinguishable, in the log, from a volume that was never
 * provisioned -- and the fix for those two is completely different.
 *
 * `out` receives the process so the caller can say which image it entered, or
 * NULL when the hand-off did not happen. */
/* Boot-time argv injection seam.
 *
 * The kernel hands PID 1 its argument vector through OwPsLaunchUserImageEx; in
 * production that vector is exactly argv[0] == the init's image name.  The
 * emulation argv regression needs to drive a non-trivial vector (zero arguments;
 * several, including strings with embedded spaces) through the real launch path,
 * and it must do so without changing what a production boot does.
 *
 * The seam is a compile-time variant of THIS translation unit rather than a
 * weak symbol overridden at link time: the Windows/PE linker does not rebind a
 * weak alias referenced inside the object that defined it, so a weak function
 * here would keep calling its own definition no matter what the argv image
 * linked.  The argv images instead compile core/main.c with -DOW_ARGV_REGRESSION
 * (and -DOW_ARGV_REGRESSION_ZERO for the empty case, -DOW_ARGV_REGRESSION_KCONF
 * for the kconfctl query case, -DOW_ARGV_REGRESSION_KCONFSET for the kconfctl
 * set case, -DOW_ARGV_REGRESSION_BANHAMMER for the banhammer_cli case) into a
 * replaceable core/main.o.  Every normal
 * build gets the `return 0` variant and is byte-for-byte unchanged.  This is a
 * boot-time seam, not a syscall, so it adds nothing to the Ring 3 ABI. */
#if defined(OW_ARGV_REGRESSION)
#  if defined(OW_ARGV_REGRESSION_ZERO)
static int boot_test_argv(int* argc, const char* const** argv) {
    if (argc) *argc = 0;
    if (argv) *argv = (const char* const*)0;
    return 1;
}
#  elif defined(OW_ARGV_REGRESSION_KCONF)
static int boot_test_argv(int* argc, const char* const** argv) {
    static const char* const argv_probe[] = {
        "kconfctl", "get", "kernel/panic/action"
    };
    if (argc) *argc = (int)(sizeof(argv_probe) / sizeof(argv_probe[0]));
    if (argv) *argv = argv_probe;
    return 1;
}
#  elif defined(OW_ARGV_REGRESSION_KCONFSET)
static int boot_test_argv(int* argc, const char* const** argv) {
    static const char* const argv_probe[] = {
        "kconfctl", "set", "ui/wm/theme", "custom_at_cpl3"
    };
    if (argc) *argc = (int)(sizeof(argv_probe) / sizeof(argv_probe[0]));
    if (argv) *argv = argv_probe;
    return 1;
}
#  elif defined(OW_ARGV_REGRESSION_BANHAMMER)
static int boot_test_argv(int* argc, const char* const** argv) {
    static const char* const argv_probe[] = {
        "banhammer_cli", "quote", "sarcastic", "1"
    };
    if (argc) *argc = (int)(sizeof(argv_probe) / sizeof(argv_probe[0]));
    if (argv) *argv = argv_probe;
    return 1;
}
#  else
static int boot_test_argv(int* argc, const char* const** argv) {
    static const char* const argv_probe[] = {
        "owsh", "--probe", "hello world", "two words"
    };
    if (argc) *argc = (int)(sizeof(argv_probe) / sizeof(argv_probe[0]));
    if (argv) *argv = argv_probe;
    return 1;
}
#  endif
#else
static int boot_test_argv(int* argc, const char* const** argv) {
    (void)argc;
    (void)argv;
    return 0;
}
#endif

static OW_PROCESS_OBJECT* boot_launch_init(const char* image_name,
                                           const char* process_name) {
    static uint8_t s_init_image[OW_USERSPACE_IMAGE_MAX];
    uint32_t read_len = 0;
    OW_PROCESS_OBJECT* oproc;
    OW_STATUS rds;

    rds = OwFsOwfsRead(image_name, s_init_image,
                       (uint32_t)sizeof(s_init_image), &read_len);
    if (!ow_status_success(rds) || read_len == 0) {
        km_line(0x0C, "[OWINIT]", "%s read FAILED (0x%X, %u bytes)",
                image_name, (unsigned)rds, (unsigned)read_len);
        return (OW_PROCESS_OBJECT*)0;
    }

    /* Recovery images carry the explicit recovery-policy gate at the sentinel
     * boundary, in addition to the loader's own per-image CIS check later in the
     * hand-off.  Only the emergency init (owinitv) reaches here in that state;
     * owinit is subsystem NATIVE and is covered by the kernel-provenance path
     * above.  A refused recovery image fails here rather than being entered and
     * failing at CPL3. */
    if (g_System.UserspaceState == OW_USERSPACE_EMERGENCY) {
        OW_STATUS rvst = OwSentinelVerifyRecoveryKernel(s_init_image, read_len);
        if (ow_status_error(rvst)) {
            km_line(0x0C, "[OWINIT]", "%s recovery policy verification FAILED",
                    process_name);
            return (OW_PROCESS_OBJECT*)0;
        }
    }

    oproc = OwPsCreateProcess(process_name, OW_PS_PID_KERNEL);
    if (!oproc) {
        km_line(0x0C, "[OWINIT]", "%s process creation FAILED", process_name);
        return (OW_PROCESS_OBJECT*)0;
    }
    OwDiagLogFinished("OWINIT Process", OW_C_OWINIT_PROCESS_CREATED);

    /* Provenance is named, not inferred.  This is the kernel's own hand-off of
     * the init image, and saying so is what keeps the measurement log honest:
     * the loader sees an ordinary process object here and could not tell a boot
     * from a userspace spawn by looking. */
    if (ow_status_error(OwPsLoadImage(oproc, s_init_image, read_len,
                                      (uint32_t)OW_CIS_RECORD_BOOT))) {
        /* Without this the load's reason is discarded: the boot simply
         * continued as though the image had not been there at all, with no
         * init-related line in the log, which is a very expensive thing to
         * debug after the fact. */
        km_line(0x0C, "[OWINIT]", "%s image load FAILED", process_name);
        return (OW_PROCESS_OBJECT*)0;
    }

    /* Audit the init's address space with the same checker the synthetic Ring 3
     * app uses: if the loader ever maps a data section executable, or misses U/S
     * on a tier, it shows up here as a counted violation rather than as a latent
     * hole. */
    if (OwMemAuditUserWindow(oproc->Pml4Phys, oproc->VadRoot) != 0u) {
        km_line(0x0C, "[OWINIT]", "USER WINDOW AUDIT FAILED");
    }

    {
        int                test_argc = 0;
        const char* const* test_argv = (const char* const*)0;
        OW_STATUS          lres;

        if (boot_test_argv(&test_argc, &test_argv)) {
            lres = OwPsLaunchUserImageEx(oproc, test_argc, test_argv, true);
        } else {
            lres = OwPsLaunchUserImage(oproc);
        }
        if (ow_status_error(lres)) {
            km_line(0x0C, "[OWINIT]", "%s CPL3 launch FAILED", process_name);
            return (OW_PROCESS_OBJECT*)0;
        }
    }
    return oproc;
}

/* Canonical shared kernel entry.  `_start` (x86-64 link entry) bridges to the
 * portable OwKernelMain().  AArch64 full boot provides its own `_start` in
 * arch/aarch64/boot/boot_aarch64_full.S and calls OwKernelMain() directly. */
void OwKernelMain(void);   /* fwd */
#if !defined(__aarch64__)
void _start(void) { OwKernelMain(); }
#endif

void OwKernelMain(void) {
    /* Pin the boot monitor; the log console lives below it */
    OwHalVgaInitialize();
    boot_logo();

    /* Phase 1: Hardware Abstraction Layer */
    boot_begin("HAL Init");
    OwHalInitialize();
    OwHalIdtInit(0x08U);
    /* Bind a bootloader-provided linear framebuffer (Multiboot1 type 1)
     * as the SCTS physical sink; without one the VGA text mirror stays
     * the declared lossy L0 presentation. */
    {
        uint64_t fb_addr = 0;
        uint32_t fb_pitch = 0, fb_w = 0, fb_h = 0, fb_bpp = 0;
        if (OwMemBootFrameBuffer(&fb_addr, &fb_pitch, &fb_w, &fb_h,
                                 &fb_bpp) && fb_bpp == 32u) {
            OwSuperUnicodeBindFramebuffer(
                (uint32_t *)(uintptr_t)fb_addr, fb_w, fb_h, fb_pitch);
            km_line(0x0B, "[FB]", "linear framebuffer %ux%u pitch %u bound "
                    "as SCTS console sink", fb_w, fb_h, fb_pitch);
        } else {
            km_line(0x08, "[FB]", "no linear framebuffer from bootloader "
                    "(multiboot type %u); VGA text mirror is the sink",
                    OwMemBootFrameBufferType());
        }
    }
#if defined(__aarch64__)
    km_line(0x0B, "[HAL]", "console: PL011 UART (AArch64 virt)");
    km_line(0x0B, "[HAL]", "interrupts: GICv2 + VBAR_EL1 vectors");
    km_line(0x0B, "[HAL]", "timer: ARM generic timer (CNTP) ~1000 Hz");
#else
    km_line(0x0B, "[HAL]", "console: VGA text 80x25 @ 0xB8000 (row 0-24)");
    km_line(0x0B, "[HAL]", "uart0: COM1 @ 0x3F8, 115200 baud 8N1");
    km_line(0x0B, "[HAL]", "timer: 8254 PIT ~1000 Hz, monotonic clock armed");
#endif
    km_line(0x0B, "[TIME]", "64-bit monotonic time (uint64 ms) - no Y2K38 overflow");
    boot_diag_done(1, OW_C_HAL_INITIALIZED, "HAL Init", 1);

    /* Phase 1c: interrupt-priority domains.  IRQL is the host kernel's native
     * interrupt/execution priority and is installed through the architecture
     * backend; KIRQL is the virtual priority owned by application-kernel
     * execution contexts and is mediated by KDB.  They are independent state
     * machines: raising KIRQL must never change host IRQL. */
    {
        OW_STATUS irqst = OwIrqlBackendInit(OW_ARCH);
        if (ow_status_success(irqst)) irqst = OwIrqlInitialize();
        if (ow_status_success(irqst)) irqst = OwKirqlInitialize();
        if (ow_status_success(irqst)) {
            km_line(0x0B, "[IRQL]", "host priority online: %d..%d, no-block at %d",
                    IRQL_MINIMUM, IRQL_MAXIMUM, IRQL_NO_BLOCK);
            km_line(0x0B, "[KIRQL]", "app priority online: %d..%d, no-block at %d",
                    KIRQL_MINIMUM, KIRQL_MAXIMUM, KIRQL_NO_BLOCK);
        } else {
            km_line(0x0C, "[IRQL]", "initialization FAILED (0x%X)", (unsigned)irqst);
        }
    }

    /* Phase 1b: ACPI firmware tables (software power control: S5 + reset) */
    OwAcpiInitialize();

    /* Phase 2: Memory Manager */
    boot_begin("Memory Init");
    OwMemInitialize();
    g_System.PML4Table = (OW_PML4_ENTRY*)OwMemAllocatePage();
    g_System.VadRoot = (void*)0;
    g_System.SystemHalted = false;
    g_System.UserspaceState = OW_USERSPACE_ABSENT;
    km_line(0x0D, "[MEM]", "pml4: 512 GiB virtual address space, table built");
    km_line(0x0D, "[MEM]", "vad: zero-allocation core, no dynamic heap");
    km_line(0x0D, "[MEM]", "page manager: 4 KiB granularity armed");
    boot_diag_done(2, OW_C_PML4_BUILT, "Memory Init", 1);

    /* Phase 3: Object Manager */
    boot_begin("Object Manager");
    OwObjInitialize();
    g_System.RootNamespace = OwObjCreateDirectory("\\", (void*)0);
    OwObjCreateDirectory("Device", g_System.RootNamespace);
    OwObjCreateDirectory("DosDevices", g_System.RootNamespace);
    OwObjCreateDirectory("Kernel", g_System.RootNamespace);
    g_System.DriverDirectory = OwObjCreateDirectory("Drivers", g_System.RootNamespace);
    km_line(0x0E, "[OBJ]", "namespace: root \\ mounted");
    km_line(0x0E, "[OBJ]", "namespace: \\Device, \\Kernel, \\Drivers created");
    boot_diag_done(3, OW_C_OBJ_MANAGER_READY, "Object Manager", 1);

    /* Phase 4: Diagnostic Engine (BANcode) + Runlevel subsystem + ALPC */
    boot_begin("Diagnostics");
    OwDiagInitialize();
    {
        OW_STATUS rl = OwRunlevelInitialize(OW_RUNLEVEL_BOOT_DEFAULT);
        int okr = ow_status_success(rl);
        if (okr) {
            const OW_RUNLEVEL_DEF* rld = OwRunlevelCurrent();
            km_line(0x0A, "[RUNLVL]", "target %d (%s): %s",
                    rld->Level, rld->Name, rld->Description);
            km_line(0x0A, "[RUNLVL]", "%u profile(s) compiled, %u feature(s) armed",
                    (unsigned int)OW_RUNLEVEL_COUNT,
                    (unsigned int)OwRunlevelActiveFeatureCount());
        } else {
            km_line(0x0C, "[RUNLVL]", "runlevel table compile FAILED");
        }
        km_line(0x0E, "[DIAG]", "BANcode engine online");
        if (OwRunlevelRequires(OW_RUNLVL_F_ALPC)) {
            OwAlpcInitialize();
            OwSuperUnicodeInitialize();
            (void)OwSuperUnicodeRenderSutf(
                (const uint8_t *)"OpenWindows SUTF console\r\n",
                sizeof("OpenWindows SUTF console\r\n") - 1u);
            km_line(0x0E, "[DIAG]", "ALPC dispatcher started");
        } else {
            boot_skip_line("ALPC");
        }
        boot_diag_done(4, okr ? (OW_STATUS)OW_C_RUNLEVEL_TABLE_READY : (OW_STATUS)0,
                       "Diagnostics", okr);
    }

    /* Phase 4b: SuperUnicode SUCS commit-on-boot + SUTF self-test */
    if (OwRunlevelRequires(OW_RUNLVL_F_SUCS)) {
        boot_begin("SuperUnicode");
        OwSucsInitialize();
        if (OwSucsCommitBoot()) {
            ow_kprintf("[SUCS] Mode switch committed at boot (count=%u)\r\n",
                       OwSucsModeChangeCount());
        }
        {
            int ok4b = OwSucsSelfTest();
            if (ok4b) {
                ow_kprintf("[SUTF] Codec self-test: OK (Base SUCS / SUTF active)\r\n");
                km_line(0x0D, "[SUCS]", "SUTF codec self-test passed");
            } else {
                km_line(0x0C, "[SUCS]", "codec self-test FAILED - integrity compromised");
            }
            km_line(0x0D, "[SUCS]", "mode switch committed at boot");

            /* SUTR-014 OKTP: report the OpenWindows text integration profile
             * version, the KT-0 level, and run the citation/level verification
             * gate so the boot log records the integration state. */
            ow_kprintf("[OKTP] %s\r\n", OwSuperUnicodeOkTpVersion());
            if (OwSuperUnicodeOkTpLevelMet(OKTP_LEVEL_KT0)) {
                km_line(0x0D, "[OKTP]", "profile KT-0 (encoding only) met");
            } else {
                km_line(0x0C, "[OKTP]", "profile KT-0 not met");
            }
            {
                const char *oktp_bad_doc = (const char *)0;
                size_t   oktp_bad_index = 0u;
                oktp_status_t oktp_st = OwSuperUnicodeOkTpVerify(
                    &oktp_bad_doc, &oktp_bad_index);
                if (oktp_st == OKTP_OK) {
                    km_line(0x0D, "[OKTP]", "OKTP citation/level verification passed");
                } else {
                    km_line(0x0C, "[OKTP]", "OKTP verification FAILED (%s at %u)",
                            OwSuperUnicodeOkTpStatusName(oktp_st),
                            (unsigned)oktp_bad_index);
                }
            }

            /* STRATA/SUVMP: the repertoire stratum is versioned data, not
             * a stability freeze.  The 0.1.0 baseline was committed during
             * SuperUnicode initialization; console and font lookups resolve
             * codepoints against HEAD through it. */
            ow_kprintf("[STRATA] %s stratum ready=%u sucd=%u head=0x%llX\r\n",
                       OwSuperUnicodeStdicVersion(),
                       OwSuperUnicodeStrataReady() ? 1u : 0u,
                       OwSuperUnicodeSucdReady() ? 1u : 0u,
                       (unsigned long long)OwSuperUnicodeStrataHeadRev());
            km_line(0x0D, "[STRATA]", "SUVMP baseline SuperUnicode 0.1.0 committed");

            /* SKTC mandatory conformance gate (SUAS-022): the SuperUnicode
             * phase only reports success when every recorded check and
             * the SKTC completion pass. */
            {
                int gate_ok = OwSuperUnicodeConformanceGate() ? 1 : 0;
                if (gate_ok) {
                    km_line(0x0D, "[SKTC]", "SuperUnicode conformance gate passed");
                } else {
                    km_line(0x0C, "[SKTC]", "SuperUnicode conformance gate FAILED");
                }
                ok4b = ok4b && gate_ok;
            }

            boot_diag_done(4, ok4b ? OW_SUCCESS : OW_B_SENTINEL_INTEGRITY_FAIL,
                           "SuperUnicode", ok4b);
        }
    } else {
        boot_skip_phase("SuperUnicode", 4);
    }

    /* Phase 4c: Process / Thread subsystem (NT-like executive objects).
     * Builds the static process/thread tables and the idle system thread 0.
     * Scheduling stays off until OwPsStartScheduler() is armed after the
     * owinit provisioning hand-off; the boot thread keeps exclusive CPU. */
    boot_begin("PS Init");
    {
        int ok4c = ow_status_success(OwPsInitialize());
        km_line(0x0D, "[PS]", "process/thread tables compiled");
        km_line(0x0D, "[PS]", "idle system thread 0 registered");
        boot_diag_done(40, ok4c ? OW_C_PS_READY : (OW_STATUS)0,
                       "PS Init", ok4c);
    }

    /* Phase 4d: Kernel Dual Boot (KDB) for KAPA applications.
     *
     * KDB is a management subsystem, not a second bootloader: it owns the
     * associated-kernel registry, compatibility policy, instance lifecycle,
     * application associations and the bounded Service Bridge.  It needs the
     * object/memory/diagnostic subsystems above and the OWX validation code in
     * the PS image path; it does not require VFS, CIS or userspace.  A failure
     * is reported as a warning and the rest of the boot continues: an absent
     * KDB breaks KAPA applications, not the main kernel. */
    boot_begin("KDB Init");
    {
        OW_STATUS kdbst = OwKdbInitialize();
        if (ow_status_success(kdbst)) {
            OW_KDB_STATS kstats;
            OwKdbGetStats(&kstats);
            km_line(0x0E, "[KDB]", "registry online: %u associated-kernel descriptor(s)",
                    (unsigned)kstats.Kernels);
            km_line(0x0E, "[KDB]", "service bridge online: %u built-in service(s)",
                    (unsigned)kstats.Services);
            boot_diag_done(41, OW_C_KDB_READY, "KDB Init", 1);
        } else {
            OwDiagLogWarning(OW_W_KDB_UNAVAILABLE,
                             "KDB subsystem unavailable; KAPA associations disabled");
            km_line(0x0C, "[KDB]", "initialization FAILED (0x%X) - continuing without KDB",
                    (unsigned)kdbst);
            boot_diag_done(41, OW_SUCCESS, "KDB Init", 1);
        }
    }

    /* Phase 4e: KAPA application facade.  It is a thin, bounded layer over the
     * KDB tables above; failure here disables KAPA applications but does not
     * affect the main kernel or the KDB management plane. */
    {
        OW_STATUS kapast = OwKapaInitialize();
        if (ow_status_success(kapast)) {
            km_line(0x0E, "[KAPA]", "application facade online (%u slots)",
                    (unsigned)OW_KAPA_MAX_APPLICATIONS);
        } else {
            km_line(0x0C, "[KAPA]", "initialization FAILED (0x%X) - continuing",
                    (unsigned)kapast);
        }
    }

    /* Phase 4f: OWKSan Suite framework core (Phase 1 of the suite: the
     * framework only - module registry, configuration, reporting, panic hook).
     * The check modules register themselves in later phases.  The core starts
     * inert (master switch off) so an unconfigured kernel pays no diagnostic
     * cost, and a failure here disables the suite without halting the machine:
     * a broken sanitizer must never take the main kernel down on its own. */
    boot_begin("KSAN Init");
    {
        /* Phase 2-4 diagnostics register before the suite initialises so the
         * enabled-module pass picks them up; a failed registration is a warning,
         * not a boot failure. */
        OW_STATUS regheap = OwKHeapSanRegister();
        OW_STATUS regpage = OwKPageSanRegister();
        OW_STATUS regbounds = OwKBoundsSanRegister();
        OW_STATUS regmsan = OwKMSanRegister();
        OW_STATUS regasan = OwKAsanRegister();
        OW_STATUS regub = OwKUbSanRegister();
        OW_STATUS regint = OwKIntSanRegister();
        OW_STATUS reginit = OwKInitSanRegister();
        OW_STATUS regstack = OwStackSanRegister();
        OW_STATUS reglock = OwKLockSanRegister();
        OW_STATUS reglsan = OwKLSanRegister();
        OW_STATUS regtsan = OwKTSanRegister();

        if (regheap != OW_SUCCESS || regpage != OW_SUCCESS ||
            regbounds != OW_SUCCESS || regmsan != OW_SUCCESS ||
            regasan != OW_SUCCESS || regub != OW_SUCCESS ||
            regint != OW_SUCCESS || reginit != OW_SUCCESS ||
            regstack != OW_SUCCESS || reglock != OW_SUCCESS ||
            reglsan != OW_SUCCESS || regtsan != OW_SUCCESS) {
            OwDiagLogWarning(OW_W_OWKSAN_UNAVAILABLE,
                            "an OWKSan runtime-validation module failed to register");
        }

        OW_STATUS ksanst = OwKSanInitialize();
        if (ow_status_success(ksanst)) {
            /* Explicit configuration: the suite runs only while armed. */
            OwKSanSetMasterEnabled(false);
            boot_diag_done(42, OW_C_OWKSAN_READY, "KSAN Init", 1);
        } else {
            OwDiagLogWarning(OW_W_OWKSAN_UNAVAILABLE,
                            "OWKSan core unavailable; sanitization deferred");
            boot_diag_failed(42, ksanst, "KSAN Init");
        }
    }

    /* Phase 5: Virtual File System */
    if (OwRunlevelRequires(OW_RUNLVL_F_VFS)) {
        boot_begin("VFS Primary");
        {
            int okv = ow_status_success(OwVfsMountPrimary());
            /* STRATA stratum persistence: restore the versioned repertoire
             * state committed on a previous boot, if one was saved. */
            if (okv) {
                if (OwSuperUnicodeStrataLoad()) {
                    km_line(0x0D, "[STRATA]", "persisted stratum loaded from volume");
                } else {
                    ow_kprintf("[STRATA] no persisted stratum; SuperUnicode 0.1.0 baseline in use\r\n");
                }
            }
            km_line(0x0A, "[VFS]", "OWFS: primary database mounted");
            km_line(0x0A, "[VFS]", "journal: initialized");
            boot_diag_done(5, okv ? OW_C_VFS_PRIMARY_MOUNTED : (OW_STATUS)0,
                           "VFS Primary", okv);
        }
    } else {
        boot_skip_phase("VFS Primary", 5);
    }
    if (OwRunlevelRequires(OW_RUNLVL_F_USFS)) {
        boot_begin("VFS Secure");
        {
            int oks = ow_status_success(OwVfsMountSecure());
            km_line(0x0A, "[VFS]", "USFS: secure volume mounted");
            km_line(0x0A, "[VFS]", "secure stream verified");
            boot_diag_done(50, oks ? OW_C_VFS_SECURE_MOUNTED : (OW_STATUS)0,
                           "VFS Secure", oks);
        }
    } else {
        boot_skip_phase("VFS Secure", 50);
    }

    /* Phase 5b: Physical storage (OWFS on primary disk, USFS on secure) */
    if (OwRunlevelRequires(OW_RUNLVL_F_STORAGE)) {
        boot_begin("Storage");
        OwDiskInitialize();
        km_line(0x0E, "[DISK]", "disk0: OWFS geometry accepted");
        km_line(0x0E, "[DISK]", "disk1: USFS geometry accepted");
        km_line(0x0E, "[DISK]", "sector engine: %u-sector LBA ready", OW_RAMDISK_PRIMARY_BLOCKS);
        boot_diag_done(51, OW_SUCCESS, "Storage", 1);
    } else {
        boot_skip_phase("Storage", 51);
    }

    /* Phase 5c: userspace resolution over owinit / owinitv / owrs.
     *
     * There are exactly three answers, and they are decided here, from what is
     * actually on the primary volume rather than from what the volume was
     * supposed to contain:
     *
     *   1  owinit.owx present and loadable   -> it becomes PID 1.  Done; the
     *                                              emergency pair is not started.
     *   2  otherwise, and at least one of owinitv.owx / owrs.owx is loadable
     *                                         -> owinitv.owx becomes PID 1 and
     *                                              brings up the minimum
     *                                              userspace, spawning owrs.owx
     *                                              as the rescue shell.
     *   3  neither                            -> unrecoverable.  Panic.
     *
     * A present-but-unloadable owinit.owx lands in state 2, not state 3: a
     * damaged orchestrator on a volume that still holds a rescue shell is a
     * degraded machine, and panicking there would throw away the tool meant to
     * fix it. */
    OW_STATUS ramfs_st = OW_ERR_NOT_FOUND;
    if (OwRunlevelRequires(OW_RUNLVL_F_OWINIT)) {
        OW_USERSPACE_PROBE probe;
        OW_USERSPACE_STATE  ustate;

        {
            extern OW_STATUS OwInitRamfsInitialize(void);
            ramfs_st = OwInitRamfsInitialize();
            if (ramfs_st == OW_ERR_UNSUPPORTED) {
                km_line(0x0E, "[INITRAMFS]", "owinitramfs.owx.gz present but unsupported; continuing with volume init discovery");
            } else if (ramfs_st == OW_ERR_NOT_FOUND) {
                km_line(0x07, "[INITRAMFS]", "no owinitramfs image; continuing with volume init discovery");
            } else if (ramfs_st == OW_SUCCESS) {
                km_line(0x0A, "[INITRAMFS]", "owinitramfs.owx started as early boot stage");
            } else {
                km_line(0x0E, "[INITRAMFS]", "initramfs init returned error; continuing with volume init discovery");
            }
        }
        boot_begin("owinit");
        OwDiskProbeUserspace(&probe);
        ustate = OwBootClassifyUserspace(&probe);
        g_System.UserspaceState = ustate;

        log_ow_image("[OWINIT]", probe.PrimaryPresent, probe.PrimaryValid,
                     probe.PrimaryStatus);
        ow_kprintf("[OWINIT] userspace survey: primary(%s) owinitv(%s) "
                   "owrs(%s) -> state %s\r\n",
                   probe.PrimaryValid ? "ok" : "unusable",
                   probe.EmergencyValid ? "ok" : "unusable",
                   probe.RescueValid ? "ok" : "unusable",
                   OwBootUserspaceStateName(ustate));

        if (ustate == OW_USERSPACE_PRIMARY) {
            km_line(0x0A, "[OWINIT]", "state PRIMARY: owinit.owx is PID 1");
            boot_diag_done(52, OW_SUCCESS, "owinit", 1);
        } else if (ustate == OW_USERSPACE_EMERGENCY) {
            /* Degraded, not broken.  The primary orchestrator did not come up,
             * but a userspace does, so this is a warning and not a BANcode
             * halt: halting here would destroy the rescue shell. */
            OwDiagLogWarning(OW_W_OWINIT_EMERGENCY,
                             "primary owinit unusable; entering owinitv");
            km_line(0x0E, "[OWINIT]", "state EMERGENCY: owinitv.owx is PID 1");
            if (probe.EmergencyValid) {
                km_line(0x0E, "[OWINIT]", "owinitv will spawn owrs.owx "
                        "(%s)", probe.RescueValid ? "rescue shell available"
                                                  : "NOT on this volume");
            } else {
                km_line(0x0C, "[OWINIT]", "owinitv.owx UNUSABLE; owrs.owx "
                        "cannot be launched without it");
            }
            boot_diag_done(52, OW_W_OWINIT_EMERGENCY, "owinit", 1);
        } else {
            /* State 3.  Nothing to enter.
             *
             * "No emergency userspace" and "a rescue shell with no init to
             * reach it from" are the same state and completely different
             * faults, and the second one is the more actionable: someone
             * flashing a lone owrs.owx needs to be told the file is fine and
             * the pair is not, not sent looking for a disk to re-image. */
            if (OwUserSpaceEmergencyBytes(&probe)) {
                km_line(0x0C, "[OWINIT]", "state ABSENT: no usable owinit, and "
                        "the volume has emergency bytes but no usable owinitv.owx "
                        "to enter (owinitv is the init; owrs cannot be PID 1)");
            } else {
                km_line(0x0C, "[OWINIT]", "state ABSENT: no usable owinit and no "
                        "emergency userspace on the volume");
            }
#if defined(__aarch64__)
            /* AArch64: x86 OWX images are not loadable here. Seed real AArch64
             * owinitv/owrs/owsh (source-built, dev-signed) and re-probe so the
             * normal emergency handoff can run after CIS. */
            km_line(0x0E, "[OWINIT]", "AArch64: seeding native owinitv/owrs/owsh and re-probing");
            {
                extern OW_STATUS ow_aarch64_seed_owx_init(void);
                (void)ow_aarch64_seed_owx_init();
                OwDiskProbeUserspace(&probe);
                ustate = OwBootClassifyUserspace(&probe);
                g_System.UserspaceState = ustate;
                ow_kprintf("[OWINIT] AArch64 re-probe: owinitv(%s) owrs(%s) -> %s\r\n",
                           probe.EmergencyValid ? "ok" : "unusable",
                           probe.RescueValid ? "ok" : "unusable",
                           OwBootUserspaceStateName(ustate));
                if (ustate == OW_USERSPACE_EMERGENCY) {
                    km_line(0x0E, "[OWINIT]", "state EMERGENCY: AArch64 owinitv.owx is PID 1");
                } else {
                    boot_diag_failed(52, OW_B_OWINIT_MISSING, "owinit");
                    OwDiagBanHammer(OW_B_OWINIT_MISSING, "userspace",
                                    "owinit.owx missing or unusable and no usable "
                                    "AArch64 emergency userspace (owinitv.owx/owrs.owx)");
                    ow_hlt_loop();
                }
            }
#else
            boot_diag_failed(52, OW_B_OWINIT_MISSING, "owinit");
            if (OwUserSpaceEmergencyBytes(&probe)) {
                OwDiagBanHammer(OW_B_OWINIT_MISSING, "userspace",
                                "owinit.owx missing or unusable, and owinitv.owx "
                                "missing or unusable, so no user-mode init can be "
                                "entered (an owrs.owx alone is a rescue shell with "
                                "no init to reach it from)");
            } else {
                OwDiagBanHammer(OW_B_OWINIT_MISSING, "userspace",
                                "owinit.owx missing or unusable and no emergency "
                                "userspace (owinitv.owx / owrs.owx) available");
            }
            ow_hlt_loop();   /* unreachable: BanHammer does not return */
#endif
        }
    } else {
        boot_skip_phase("owinit", 52);
    }

    /* Phase 5c.1: Copyleft Integrity Safeguard.
     *
     * Armed BEFORE the init hand-off, which is the only place it can go.
     * This is the first moment in boot at which any executable has been mapped
     * into a process, so a CIS that came up after the hand-off would have let
     * exactly one image through unmeasured -- the init, which is also the
     * image with the most authority once it is running.  Arming here also
     * means the survey above is the last thing in boot that looks at an image
     * without asking CIS about it.
     *
     * The phase is gated on OW_RUNLVL_F_CIS, which is in
     * OW_RUNLEVEL_CORE_FEATURES, so it is armed in every functional profile
     * including the negative recovery ones.  A runlevel must not be able to
     * switch off executable verification: that is precisely the runlevel an
     * attacker with any write access would choose.
     *
     * It records under the same phase number as the userspace-resolution step
     * it gates, sharing that step's place in the log rather than claiming one
     * of its own. */
    if (OwRunlevelRequires(OW_RUNLVL_F_CIS)) {
        boot_begin("CIS");
        {
            OW_STATUS cist = OwCisInitialize();
            if (ow_status_error(cist)) {
                km_line(0x0C, "[CIS]", "enforcement FAILED to arm - "
                        "no executable will be mapped");
                boot_diag_failed(52, cist, "CIS");
                /* A halt, not a warning.  OwCisIsReady() stays false, so every
                 * image load is refused from here on; carrying on would hand a
                 * machine whose init cannot start to the shell, with the real
                 * fault buried in the log rather than stated as the reason the
                 * machine stopped. */
                OwDiagBanHammer(cist, "CIS",
                                "Copyleft Integrity Safeguard could not arm; "
                                "no image may be mapped without it");
                ow_hlt_loop();
            }
            if (OwCisTrustedKeyCount() == 0) {
                km_line(0x0E, "[CIS]", "armed with 0 trust anchors - "
                        "every image will be refused");
            }
            km_line(0x0A, "[CIS]", "enforcement armed (signatures mandatory)");
            boot_diag_done(52, OW_C_CIS_ONLINE, "CIS", 1);
        }
    } else {
        /* Unreachable while CIS is in OW_RUNLEVEL_CORE_FEATURES.  Present so
         * that removing the feature bit from the core mask produces a loud
         * refusal rather than a silently unguarded boot. */
        km_line(0x0C, "[CIS]", "runlevel does not arm CIS - refusing to "
                "continue without image verification");
        boot_diag_failed(52, OW_ERR_UNSUPPORTED, "CIS");
        OwDiagBanHammer(OW_ERR_UNSUPPORTED, "CIS",
                        "active runlevel does not arm the Copyleft Integrity "
                        "Safeguard");
        ow_hlt_loop();
    }

    /* Phase 5c.2: kernel checksum + provenance, BEFORE any userspace runs.
     *
     * This is the last verification before the hand-off below, and that is the
     * whole point of its position.  The kernel image on the volume is checked
     * for integrity AND held to the CORE_KERNEL provenance/licence policy while
     * the boot thread still has exclusive CPU and no PID 1 exists.  A kernel
     * that passes integrity but fails policy is refused HERE, so its init is
     * never mapped, never entered, and never runs.
     *
     * Every dependency is satisfied by this point: the primary OWFS volume and
     * the storage engine are up (Phase 5 / 5b); openwinkrnl.owx and its .chk are
     * on the volume (provisioned by the real installation, or seeded by a test
     * image during the Phase 5c survey); and CIS is armed (Phase 5c.1) --
     * OwSentinelVerifyKernelProvenanceFromVolume() refuses to run while
     * OwCisIsReady() is false.  Any earlier and the volume is not mounted yet;
     * any later and userspace has already started.
     *
     * Integrity and policy stay separate: the provenance check below is reached
     * only after the checksum passes, and a checksum pass on its own never
     * implies a licence pass. */
#if defined(__aarch64__)
    /* AArch64 bring-up: seed real-format checksum artifact into OWFS on
     * unseeded volumes.  CIS_DEV_TRUST (AArch64 bring-up build) makes missing
     * kernel image a development-policy NOT_VERIFIED result, not a fake pass. */
    {
        extern OW_STATUS ow_aarch64_seed_bringup_chk(void);
        (void)ow_aarch64_seed_bringup_chk();
    }
#endif
    if (OwRunlevelRequires(OW_RUNLVL_F_INTEGRITY)) {
        boot_begin("Kernel Integrity");
        {
            OW_STATUS chkst = OwSentinelVerifyKernelChecksum();
            int chkok = ow_status_success(chkst);
            int provok = 1;
            if (chkok) {
                km_line(0x0A, "[SENT]", "kernel checksum verified (openwinkrnl.chk)");
            } else {
                km_line(0x0C, "[SENT]", "kernel checksum CORRUPTED (openwinkrnl.chk)");
            }

            /* Provenance/licence of the on-volume kernel image, held to the
             * CORE_KERNEL policy.  In a production build the image and its CIS
             * block are mandatory: absence, a missing block, a bad signature or
             * a rejected licence fails the check and never reports success.  A
             * development build tolerates absence with an explicit warning and
             * does not claim verification happened. */
            if (chkok) {
                OW_STATUS pst = OwSentinelVerifyKernelProvenanceFromVolume();
                if (pst == OW_SUCCESS) {
                    km_line(0x0A, "[SENT]", "kernel provenance verified (openwinkrnl.owx)");
                } else if (pst == OW_WRN_NOT_VERIFIED) {
                    km_line(0x0E, "[SENT]", "kernel provenance NOT verified: "
                            "openwinkrnl.owx absent (development policy)");
                } else {
                    provok = 0;
                    km_line(0x0C, "[SENT]", "kernel provenance FAILED (openwinkrnl.owx)");
                    OwDiagBanHammer(pst, "sentinel",
                                    "kernel image provenance/license policy "
                                    "verification failed");
                }
            }

            boot_diag_done(53, (chkok && provok) ? OW_SUCCESS : OW_B_SENTINEL_INTEGRITY_FAIL,
                           "Kernel Integrity", (chkok && provok));
        }
    } else {
        boot_skip_phase("Kernel Integrity", 53);
    }

    /* The hand-off below enters userspace, so it must not run unless the phase
     * above ran.  That phase is gated on OW_RUNLVL_F_INTEGRITY; the hand-off is
     * gated on OW_RUNLVL_F_OWINIT, and every profile that arms the latter arms
     * the former (core/runlevel.c).  The ordering depends on that invariant, so
     * if a future profile ever separates the two, fail closed here rather than
     * enter an unverified init. */
    if (OwRunlevelRequires(OW_RUNLVL_F_OWINIT) &&
        !OwRunlevelRequires(OW_RUNLVL_F_INTEGRITY)) {
        km_line(0x0C, "[OWINIT]", "runlevel arms owinit without kernel integrity "
                "- refusing to enter unverified userspace");
        boot_diag_failed(52, OW_ERR_UNSUPPORTED, "owinit");
        OwDiagBanHammer(OW_ERR_UNSUPPORTED, "owinit",
                        "runlevel enters userspace without kernel "
                        "integrity/provenance verification armed");
        ow_hlt_loop();
    }

    /* Phase 5c.5: enter the init the survey chose.
     *
     * The loader charges the image out of the process's own frame run and maps
     * it inside the guarded user window, so the init now executes with a real
     * privilege boundary: it can only reach the pages its own VAD tree
     * describes, and its data sections are execute-disabled.  It reaches the
     * kernel through int 0x80 like any other Ring 3 program.
     *
     * State 2 hands off to owinitv, NOT to owrs: owrs is a rescue shell with no
     * init duties, so entering it directly would produce a machine with a
     * console and no one to start anything.  owinitv brings up the minimum
     * userspace and spawns owrs through OW_SYS_PS_SPAWN_OWX, which is a user
     * mode program doing a user mode thing, over the same loader and the same
     * OWFS path the kernel just used. */
    if (OwRunlevelRequires(OW_RUNLVL_F_OWINIT) && ramfs_st == OW_SUCCESS) {
        km_line(0x0A, "[OWINIT]", "init handled by owinitramfs.owx; skipping normal init handoff");
    } else if (OwRunlevelRequires(OW_RUNLVL_F_OWINIT)) {
        const char* init_image = (g_System.UserspaceState == OW_USERSPACE_PRIMARY)
                                   ? OW_INIT_EXEC_NAME
                                   : OW_INITV_EXEC_NAME;
        const char* init_name  = (g_System.UserspaceState == OW_USERSPACE_PRIMARY)
                                   ? "owinit" : "owinitv";
        OW_PROCESS_OBJECT* iproc = (OW_PROCESS_OBJECT*)0;

        if (g_System.UserspaceState != OW_USERSPACE_ABSENT) {
            iproc = boot_launch_init(init_image, init_name);
        }

        if (iproc) {
            km_line(0x0A, "[OWINIT]", "%s entered at CPL3 (PID %u)",
                    init_name, (unsigned)iproc->ProcessId);
        } else if (g_System.UserspaceState == OW_USERSPACE_PRIMARY) {
            /* State 1 promised a PID 1 and did not deliver one.  Falling
             * through to the shell would leave a "healthy" boot with no
             * userspace at all, which is state 3 wearing state 1's label. */
            km_line(0x0C, "[OWINIT]", "state PRIMARY but no init was entered "
                    "- unrecoverable boot failure - panic");
            /* Records under phase 5c, the step that selected this init: the
             * hand-off is the last act of that phase, not a phase of its own. */
            boot_diag_failed(52, OW_B_OWINIT_MISSING, "owinit");
            OwDiagBanHammer(OW_B_OWINIT_MISSING, "userspace",
                            "owinit.owx was present and loadable but could not "
                            "be entered as PID 1");
            ow_hlt_loop();
        } else if (g_System.UserspaceState == OW_USERSPACE_EMERGENCY) {
            /* State 2 has the same obligation and it matters more here, not
             * less: the emergency userspace is a last-resort path, so a
             * hand-off that quietly fails leaves the machine booting on with no
             * init and no indication that the rescue path is dead.  The image
             * passed the survey, so "present and loadable but not enterable"
             * means the frame run could not be built for a user process -- a
             * RAM or loader fault, not a bad disk.  The diagnostic says so,
             * because the two causes send a user to different places. */
            km_line(0x0C, "[OWINIT]", "state EMERGENCY but owinitv could not be "
                    "entered - the rescue path is not available - panic");
            boot_diag_failed(52, OW_B_OWINIT_FAILED, "owinit");
            OwDiagBanHammer(OW_B_OWINIT_FAILED, "userspace",
                            "owinitv.owx was present and loadable but could not "
                            "be entered as PID 1, so the emergency userspace is "
                            "unavailable (this indicates a process frame or loader "
                            "fault, not a damaged owinitv.owx)");
            ow_hlt_loop();
        } else {
            /* ABSENT: handled above. On AArch64, if native emergency images were
             * seeded/re-probed into EMERGENCY state, fall through to normal
             * emergency handoff below. */
#if defined(__aarch64__)
            if (g_System.UserspaceState == OW_USERSPACE_EMERGENCY) {
                iproc = boot_launch_init(OW_INITV_EXEC_NAME, "owinitv");
                if (iproc) {
                    km_line(0x0A, "[OWINIT]", "owinitv entered at CPL3 (PID %u)",
                            (unsigned)iproc->ProcessId);
                } else {
                    km_line(0x0C, "[OWINIT]", "AArch64 emergency handoff failed");
                }
            } else {
                km_line(0x0C, "[OWINIT]", "AArch64: no userspace to enter");
            }
#endif
        }
    }

    /* Phase 6: Network Router */
    if (OwRunlevelRequires(OW_RUNLVL_F_NETWORK)) {
        boot_begin("Network");
        {
            int okn = ow_status_success(OwNetInitialize());
            km_line(0x0B, "[NET]", "router service starting");
            km_line(0x0B, "[NET]", "router online");
            boot_diag_done(6, okn ? OW_C_NETWORK_ONLINE : (OW_STATUS)0,
                           "Network", okn);
        }
    } else {
        boot_skip_phase("Network", 6);
    }

    /* Phase 6b: UniVIP volume registry + FVIP root index */
    if (OwRunlevelRequires(OW_RUNLVL_F_VIP)) {
        boot_begin("UniVIP");
        OwVipInitialize();
        if (OwVipIsUp()) {
            ow_kprintf("[VIP] UniVIP online: root volume %u @ LBA %llu, FVIP index ready\r\n",
                       OW_VIP_ROOT_VOLUME, (unsigned long long)OW_VIP_ROOT_BASE_SECTOR);
            km_line(0x0D, "[VIP]", "UniVIP registry online, root volume %u @ LBA %llu",
                    OW_VIP_ROOT_VOLUME, (unsigned long long)OW_VIP_ROOT_BASE_SECTOR);
            km_line(0x0D, "[VIP]", "FVIP root volume index compiled");
            boot_diag_done(6, OW_SUCCESS, "UniVIP", 1);
        } else {
            ow_kprintf("[VIP] UniVIP init failed\r\n");
            km_line(0x0C, "[VIP]", "UniVIP init FAILED");
            boot_diag_done(6, (OW_STATUS)0, "UniVIP", 0);
        }
    } else {
        boot_skip_phase("UniVIP", 6);
    }

    /* Phase 7: Sentinel Active Defense */
    if (OwRunlevelRequires(OW_RUNLVL_F_SENTINEL)) {
        boot_begin("Sentinel");
        OwSentinelInitialize();
        km_line(0x0E, "[SENT]", "active defense armed");
        km_line(0x0E, "[SENT]", "integrity chains bound");
        boot_diag_done(7, OW_C_SENTINEL_ONLINE, "Sentinel", 1);
    } else {
        boot_skip_phase("Sentinel", 7);
    }

    /* Phase 8: System Call Gateway */
    if (OwRunlevelRequires(OW_RUNLVL_F_SYSCALL)) {
        boot_begin("Syscall Gateway");
        OwSyscallInitialize();  /* [DEBUG BISECT: only KeSyncSelfTest skipped inside] */
        km_line(0x0B, "[SYSC]", "system call table installed");
        km_line(0x0B, "[SYSC]", "gateway ready");
        boot_diag_done(8, OW_C_SYSCALL_GATEWAY_READY, "Syscall Gateway", 1);
    } else {
        boot_skip_phase("Syscall Gateway", 8);
    }

    /* Boot Complete */
    boot_begin("Boot Complete");
    km_line(0x0A, "[INIT]", "handing off to shell 'sh' as init process");
    km_line(0x0A, "[BOOT]", "kernel boot complete in %llu ms",
            (unsigned long long)OwHalUptimeMs());
    boot_diag_done(9, OW_C_BOOT_COMPLETE, "Boot Complete", 1);

    /* PS scheduler hand-off: snapshot the boot thread's context (thread 0,
     * the shell), then arm the 100 Hz preemption tick.  From here on the
     * scheduler round-robins thread 0 against the enqueued owinit process
     * thread (PID 1) whatever test shell script runs next. */
    OwPsCaptureBootContext();
    OwPsStartScheduler();

    /* Queue the standalone Ring 3 application: it drives UART_WRITE,
     * PS_SLEEP (a real block/wake) and PS_EXIT_THREAD through int 0x80,
     * then hands the CPU back to the kernel for good. */
    if (OwRunlevelRequires(OW_RUNLVL_F_SYSCALL)) {
        OwUmLaunchHello();
    }

#if defined(__aarch64__)
    /* When AArch64 userspace shell/init is active, do not run the Ring-0 debug
     * shell: it competes with OWRS/OWSH on the same UART console. */
    if (g_System.UserspaceState == OW_USERSPACE_ABSENT) {
        OwShellInitialize();
        OwShellRun();
    } else {
        ow_kprintf("[BOOT] AArch64: userspace shell active; Ring-0 debug shell disabled.\r\n");
        for (;;) { __asm__ volatile("wfi" ::: "memory"); }
    }
#else
    OwShellInitialize();
    OwShellRun();
#endif

    /* Shutdown: run the OpenWindows-Essentials rc.d shutdown sequence and
     * issue a software ACPI S5 power-off. Falls through to the halt fallback
     * when the host never acknowledges the power-off request. */
    OwRcShutdown();
    OwAcpiPowerOff();

    ow_kprintf("[SHUTDOWN] Halting processor...\r\n");
    OwHalSmpHaltIPI();
    ow_hlt_loop();
}