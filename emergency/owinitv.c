/* owinitv.c - OpenWindows emergency session initializer (.owx)
 *
 * The volatile init.  In state 2 the kernel finds no usable owinit.owx, enters
 * THIS image as PID 1 instead, and this program's whole job is to bring up the
 * minimum userspace: announce that the machine is degraded and why, start the
 * rescue shell, and then stay out of the way.
 *
 * What this deliberately does NOT do:
 *
 *   - It does not try to be owinit.  owinit parses boot directives, mounts root
 *     storage and launches a window manager; none of that is meaningful on a
 *     volume whose orchestrator is missing or corrupt, and attempting it would
 *     turn a degraded boot into a second cascade of failures on top of the first.
 *
 *   - It does not touch the kernel directly.  There is no "emergency mode", no
 *     relaxed gate, no second loader.  The kernel hands off exactly as it does
 *     for owinit.owx; everything below the hand-off is ordinary user-mode code
 *     making ordinary user-mode calls.  That is the reason the rescue path is
 *     trustworthy: it has no privileged step that ordinary boots do not also
 *     have.
 *
 *   - It does not exit.  See owinitv_main's closing note.
 *
 * C99 freestanding.  Zero heap, zero imports, zero libc. */

#include "ow_gate.h"

/* GCC emits calls to these from perfectly ordinary code -- a struct assignment
 * or an array initialiser is enough -- and in a freestanding image with no CRT
 * an unresolved one becomes an unbound IAT slot, which tools/owx_pack.py then
 * refuses to pack.  Defining them here is what keeps the image import-free. */
void* memcpy(void* dst, const void* src, unsigned long n);
void* memset(void* s, int c, unsigned long n);

void* memcpy(void* dst, const void* src, unsigned long n) {
    unsigned char*       d = (unsigned char*)dst;
    const unsigned char* s = (const unsigned char*)src;
    unsigned long        i;
    for (i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

void* memset(void* s, int c, unsigned long n) {
    unsigned char* p = (unsigned char*)s;
    unsigned long  i;
    for (i = 0; i < n; i++) p[i] = (unsigned char)c;
    return s;
}

/* The image the kernel asked us to bring up.  A name, not a handle: the rescue
 * shell is an ordinary file on the ordinary volume, reached through the ordinary
 * OWFS name lookup, and it is the same name the boot survey reported on. */
static const char k_rescue_image[] = "owrs.owx";
static const char k_shell_image[]  = "owsh.owx";

/* The primary orchestrator, named so that a human reading the serial log can
 * tell which image was rejected without cross-referencing the kernel log. */
static const char k_primary_image[] = "owinit.owx";

static void announce(void) {
    ow_gate_puts("\r\n");
    ow_gate_puts("===============================================================\r\n");
    ow_gate_puts(" OpenWindows EMERGENCY USERSpace\r\n");
    ow_gate_puts("===============================================================\r\n");
    ow_gate_puts(" The primary orchestrator (" );
    ow_gate_puts(k_primary_image);
    ow_gate_puts(") was missing or unusable on the boot volume.\r\n");
    ow_gate_puts(" owinitv.owx has been entered as PID 1 instead.\r\n");
    ow_gate_puts(" This is a DEGRADED boot: storage, drivers and services have\r\n");
    ow_gate_puts(" NOT been started. Diagnostics only.\r\n");
    ow_gate_puts("===============================================================\r\n");
}

/* Decimal, most significant digit first.
 *
 * Written out rather than using any formatting library because there is no
 * formatting library: OW_SYS_UART_WRITE takes a NUL-terminated string, so a
 * number has to become text by hand.  Digits are emitted into a fixed buffer in
 * reverse and then walked backwards, which needs no allocation. */

int owinitv_main(void);

int owinitv_main(void) {
    int64_t pid;
    const char *chosen = k_shell_image;
    announce();
    pid = ow_gate_spawn(chosen);
    if (pid < 0) {
        chosen = k_rescue_image;
        pid = ow_gate_spawn(chosen);
    }

    if (pid < 0) {
        ow_gate_puts(" owinitv: could NOT start shell (");
        ow_gate_puts(k_shell_image);
        ow_gate_puts(" / ");
        ow_gate_puts(k_rescue_image);
        ow_gate_puts(").\r\n");
        ow_gate_puts(" There is no interactive shell on this machine.\r\n");
    } else {
        ow_gate_puts(" owinitv: shell started: ");
        ow_gate_puts(chosen);
        ow_gate_puts("\r\n");
    }

    /* Park forever as PID 1.  Never return (entry trampoline would exit thread). */
    for (;;) {
#if defined(__aarch64__)
        register long x8 __asm__("x8") = 0x0D; /* YIELD */
        register long x0 __asm__("x0") = 0;
        register long x1 __asm__("x1") = 0;
        register long x2 __asm__("x2") = 0;
        __asm__ __volatile__("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
#else
        ow_gate_yield();
#endif
    }
    return 0;
}
