/* kbd.c - PS/2 keyboard driver with automatic detection (HAL component)
 *
 * Polls the classic PC 8042 / i8042 controller (ports 0x60/0x64) and
 * reports scancode set 1 key events (keycode, modifiers, press/release/
 * repeat) for the SUAS-019 STIM text input model in lib/ow_superunicode.c.
 * OwHalKbdReadChar remains as a compatibility wrapper over the same event
 * stream. No IRQs required: the shell polls in its input loop.
 *
 * Automatic detection: the controller is probed with 0xAA self-test, the
 * keyboard interface with 0xAB, then the keyboard is reset (0xFF) and
 * scanning is enabled (0xF4). Scancode set 1 is used: on PC compatibles the
 * i8042 is in translation mode and delivers set 1 to software automatically,
 * so no 0xF0 scancode-set request is made (it would be double-translated).
 * Any time-out or unexpected response marks the device as absent so the
 * shell silently falls back to UART input. */
#include "../inc/ow_hal.h"
#include "../inc/ow_io.h"
#include <stdint.h>
#include <stddef.h>

#define KBD_STATUS_PORT  0x64U
#define KBD_DATA_PORT    0x60U

#define KBD_STAT_OUT_FULL    0x01U   /* output buffer (0x60) full */
#define KBD_STAT_IN_EMPTY    0x02U   /* input buffer (0x60/0x64) empty */
#define KBD_ACK              0xFAU

#define KBD_CMD_SELF_TEST    0xAAU   /* controller self-test -> 0x55 */
#define KBD_CMD_TEST_KB      0xABU   /* test keyboard interface -> 0x00 */
#define KBD_CMD_RESET         0xFFU   /* keyboard reset -> ACK + 0xAA */
#define KBD_CMD_ENABLE        0xF4U   /* start scanning -> ACK */

#define KBD_STATUS_TIMEOUT  0x8000U

/* Scancode set 1 translation tables (0 = swallow, modifier, or unknown).
 * Non-static: lib/ow_superunicode.c builds the STIM layout from exactly
 * these tables, so HAL char output and STIM text output cannot drift. */
const char OwHalKbdPlain[128] = {
    [0x01] = 0, [0x02] = '1', [0x03] = '2', [0x04] = '3', [0x05] = '4',
    [0x06] = '5', [0x07] = '6', [0x08] = '7', [0x09] = '8', [0x0A] = '9',
    [0x0B] = '0', [0x0C] = '-', [0x0D] = '=', [0x0E] = '\b', [0x0F] = '\t',
    [0x10] = 'q', [0x11] = 'w', [0x12] = 'e', [0x13] = 'r', [0x14] = 't',
    [0x15] = 'y', [0x16] = 'u', [0x17] = 'i', [0x18] = 'o', [0x19] = 'p',
    [0x1A] = '[', [0x1B] = ']', [0x1C] = '\r', [0x1E] = 'a', [0x1F] = 's', [0x20] = 'd',
    [0x21] = 'f', [0x22] = 'g', [0x23] = 'h', [0x24] = 'j', [0x25] = 'k',
    [0x26] = 'l', [0x27] = ';', [0x28] = '\'', [0x29] = '`', [0x2B] = '\\',
    [0x2C] = 'z', [0x2D] = 'x', [0x2E] = 'c', [0x2F] = 'v', [0x30] = 'b',
    [0x31] = 'n', [0x32] = 'm', [0x33] = ',', [0x34] = '.', [0x35] = '/',
    [0x37] = '*', [0x39] = ' '
};

const char OwHalKbdShift[128] = {
    [0x02] = '!', [0x03] = '@', [0x04] = '#', [0x05] = '$', [0x06] = '%',
    [0x07] = '^', [0x08] = '&', [0x09] = '*', [0x0A] = '(', [0x0B] = ')',
    [0x0C] = '_', [0x0D] = '+', [0x1A] = '{', [0x1B] = '}', [0x1C] = '\r', [0x27] = ':',
    [0x28] = '"', [0x29] = '~', [0x2B] = '|', [0x33] = '<', [0x34] = '>',
    [0x35] = '?', [0x37] = '*', [0x39] = ' ',
    [0x10] = 'Q', [0x11] = 'W', [0x12] = 'E', [0x13] = 'R', [0x14] = 'T',
    [0x15] = 'Y', [0x16] = 'U', [0x17] = 'I', [0x18] = 'O', [0x19] = 'P',
    [0x1E] = 'A', [0x1F] = 'S', [0x20] = 'D', [0x21] = 'F', [0x22] = 'G',
    [0x23] = 'H', [0x24] = 'J', [0x25] = 'K', [0x26] = 'L',
    [0x2C] = 'Z', [0x2D] = 'X', [0x2E] = 'C', [0x2F] = 'V', [0x30] = 'B',
    [0x31] = 'N', [0x32] = 'M'
};

static uint8_t g_kbd_present = 0;
static uint8_t g_kbd_init    = 0;
static uint8_t g_shift_state = 0;
static uint8_t g_kbd_caps    = 0;
static uint8_t g_altgr_state = 0; /* right Alt (E0 38) held */
static uint8_t g_ctrl_state  = 0; /* left/right Ctrl held */
static uint8_t g_kbd_ext     = 0;
static uint8_t g_kbd_held    = 0; /* make code currently held (repeat detect) */
static uint8_t g_kbd_event_have = 0;
static OW_KBD_EVENT g_kbd_event;

static uint8_t kbd_status_wait_output(void) {
    uint32_t t;
    for (t = 0; t < KBD_STATUS_TIMEOUT; t++) {
        if (!(ow_inb(KBD_STATUS_PORT) & KBD_STAT_IN_EMPTY)) return 1;
    }
    return 0;
}

static uint8_t kbd_status_wait_input(void) {
    uint32_t t;
    for (t = 0; t < KBD_STATUS_TIMEOUT; t++) {
        if (ow_inb(KBD_STATUS_PORT) & KBD_STAT_OUT_FULL) return 1;
    }
    return 0;
}

static uint8_t kbd_write_cmd(uint8_t Command) {
    if (!kbd_status_wait_output()) return 0;
    ow_outb(KBD_STATUS_PORT, Command);
    return 1;
}

static uint8_t kbd_write_data(uint8_t Data) {
    if (!kbd_status_wait_output()) return 0;
    ow_outb(KBD_DATA_PORT, Data);
    return 1;
}

static uint8_t kbd_read_byte(void) {
    if (!kbd_status_wait_input()) return 0;
    return ow_inb(KBD_DATA_PORT);
}

static uint16_t kbd_modifiers_snapshot(void) {
    uint16_t m = 0;
    if (g_shift_state) m = (uint16_t)(m | OW_KBD_MOD_SHIFT);
    if (g_kbd_caps) m = (uint16_t)(m | OW_KBD_MOD_CAPS);
    if (g_altgr_state) m = (uint16_t)(m | OW_KBD_MOD_ALTGR);
    if (g_ctrl_state) m = (uint16_t)(m | OW_KBD_MOD_CTRL);
    return m;
}

/* Fold one raw scancode into a key event: modifier state tracking (shift
 * held, caps toggled on press only), typematic-repeat detection against
 * the currently held key, and the modifier snapshot for this event. */
static void kbd_fill_event(uint8_t Scancode, bool Extended, OW_KBD_EVENT* Out) {
    uint8_t make = (uint8_t)(Scancode & 0x7FU);
    bool release = (Scancode & 0x80U) != 0;
    uint8_t action;

    if (release) {
        action = OW_KBD_ACT_RELEASE;
    } else if (!Extended && make == g_kbd_held && make != 0U) {
        action = OW_KBD_ACT_REPEAT;
    } else {
        action = OW_KBD_ACT_PRESS;
    }

    if (Extended && make == 0x38) {              /* right Alt = AltGr */
        g_altgr_state = release ? 0U : 1U;
    }
    if (make == 0x1D) {                          /* left/right Ctrl */
        g_ctrl_state = release ? 0U : 1U;
    }
    if (make == 0x2A || make == 0x36) {          /* left/right shift */
        g_shift_state = release ? 0U : 1U;
    } else if (!release && action == OW_KBD_ACT_PRESS && make == 0x3A) {
        g_kbd_caps = g_kbd_caps ? 0U : 1U;       /* caps lock: press only */
    }

    if (!Extended) {
        if (release) {
            if (make == g_kbd_held) g_kbd_held = 0;
        } else if (action == OW_KBD_ACT_PRESS && make != 0x2AU &&
                   make != 0x36U && make != 0x3AU) {
            g_kbd_held = make;
        }
    }

    Out->keycode = Extended ? (0x8000u | (uint32_t)make) : (uint32_t)make;
    Out->modifiers = kbd_modifiers_snapshot();
    Out->action = action;
}

/* Drain the output buffer so stale bytes don't surface as input. */
static void kbd_drain(void) {
    uint32_t n;
    for (n = 0; n < 64U; n++) {
        if (!(ow_inb(KBD_STATUS_PORT) & KBD_STAT_OUT_FULL)) break;
        (void)ow_inb(KBD_DATA_PORT);
    }
}

bool OwHalKbdInitialize(void) {
    uint8_t present;
    if (g_kbd_init) return g_kbd_present != 0;
    g_kbd_init = 1;
    g_kbd_held = 0;
    g_kbd_event_have = 0;
    g_kbd_ext = 0;
    g_altgr_state = 0;
    g_ctrl_state = 0;
    present = 1;

    /* Probe (best effort, non-fatal): controller self-test 0xAA -> 0x55. */
    if (!kbd_write_cmd(KBD_CMD_SELF_TEST)) present = 0;
    else if (kbd_read_byte() != 0x55U) present = 0;

    /* Keyboard interface test 0xAB -> 0x00. */
    if (present) {
        if (!kbd_write_cmd(KBD_CMD_TEST_KB)) present = 0;
        else if (kbd_read_byte() != 0x00U) present = 0;
    }

    /* Reset 0xFF -> ACK then self-test result 0xAA. */
    if (present) {
        if (!kbd_write_data(KBD_CMD_RESET)) present = 0;
        else if (kbd_read_byte() != KBD_ACK) present = 0;
        else if (kbd_read_byte() != 0xAAU) present = 0;
    }

    /* ALWAYS attempt to enable scanning: 0xF4 -> ACK. This is what makes the
     * keyboard start streaming scan codes; some emulators (VirtualBox) stay
     * silent until the guest sends it, so never skip it even if the probe
     * above failed. */
    if (!kbd_write_data(KBD_CMD_ENABLE)) present = 0;
    else if (kbd_read_byte() != KBD_ACK) present = 0;

    kbd_drain();

    if (present) {
        g_kbd_present = 1;
        OwHalUartWriteString("[KBD] PS/2 keyboard detected (port 0x60, scancode set 1)\r\n");
        return true;
    }
    g_kbd_present = 0;
    OwHalUartWriteString("[KBD] no PS/2 keyboard response - raw scan polling active\r\n");
    return false;
}

bool OwHalKbdCanRead(void) {
    if (!g_kbd_init) return false;
    if (!g_kbd_event_have) {
        while (ow_inb(KBD_STATUS_PORT) & KBD_STAT_OUT_FULL) {
            uint8_t sc = ow_inb(KBD_DATA_PORT);
            bool extended = false;
            if (sc == 0xE0U || sc == 0xE1U) { g_kbd_ext = 1; continue; }
            if (g_kbd_ext) { extended = true; g_kbd_ext = 0; }
            kbd_fill_event(sc, extended, &g_kbd_event);
            g_kbd_event_have = 1;
            break;
        }
    }
    return g_kbd_event_have != 0;
}

bool OwHalKbdReadEvent(OW_KBD_EVENT* Out) {
    if (!Out || !OwHalKbdCanRead()) return false;
    *Out = g_kbd_event;
    g_kbd_event_have = 0;
    return true;
}

/* Compatibility char view over the event stream: press/repeat events only,
 * resolved through the same tables the STIM layout is built from. */
char OwHalKbdReadChar(void) {
    OW_KBD_EVENT ev;
    while (OwHalKbdReadEvent(&ev)) {
        uint8_t sc;
        char c;
        if (ev.action == OW_KBD_ACT_RELEASE) continue;
        if ((ev.keycode & 0x8000u) != 0) continue;
        sc = (uint8_t)ev.keycode;
        if ((ev.modifiers & OW_KBD_MOD_SHIFT) != 0) {
            c = OwHalKbdShift[sc];
        } else {
            c = OwHalKbdPlain[sc];
            if ((ev.modifiers & OW_KBD_MOD_CAPS) != 0 && c >= 'a' && c <= 'z') {
                c = (char)(c - 32);
            }
        }
        if (c != 0) return c;
    }
    return '\0';
}
