/* shell.c - OpenWindows Debug Shell (Ring 0) */
#include "../inc/ow_acpi.h"
#include "../inc/ow_diag.h"
#include "../inc/ow_ecosys.h"
#include "../inc/ow_hal.h"
#include "../inc/ow_kprintf.h"
#include "../inc/ow_mem.h"
#include "../inc/ow_memory.h"
#include "../inc/ow_net.h"
#include "../inc/ow_rc.h"
#include "../inc/ow_runlevel.h"
#include "../inc/ow_sentinel.h"
#include "../inc/ow_shell.h"
#include "../inc/ow_string.h"
#include "../inc/ow_syscall.h"
#include "../inc/ow_superunicode.h"
#include "../inc/ow_vfs.h"
#include "../storage/owdisk.h"

static char g_CmdLine[512];

/* Submitted-line history (Up/Down recall, SUAS-003/019): newest last,
 * consecutive duplicates collapsed.  g_HistNav is the recall position
 * (-1 = the line being edited, whose in-progress text is stashed in
 * g_HistStash when recall first steps away from it). */
#define SHELL_HISTORY_MAX 12u
static char g_History[SHELL_HISTORY_MAX][sizeof(g_CmdLine)];
static uint32_t g_HistoryCount;
static int g_HistNav = -1;
static char g_HistStash[sizeof(g_CmdLine)];
static bool g_ShellRunning = false;
static uint32_t g_AutoIdx = 0;

/* Current working directory for the navigation commands (pwd/cd/ls/dir).  The
 * shell is one Ring 0 context, so a single inode and its rendered path are
 * enough; there is no per-process CWD.  Root is OWFS inode 0, set explicitly in
 * OwShellInitialize so the value never depends on zero-initialised BSS
 * coincidentally matching the root inode. */
static uint32_t g_CwdInode = 0;
static char     g_CwdPath[256] = "/";

/* The diagnostics started with the existing test scripts -- help, SUCS mode
 * switches, the UniVIP volume registry, and the OWFS store bring-up -- are now
 * part of the kernel itself: right after boot the shell (as init) runs them
 * automatically. Nothing has to be typed in from outside; the transcript below
 * is produced by the kernel source alone. */
static const char *const k_InitScript[] = {
    "help",
    "status",
    "runlevel",
    "runlevel list",
    "runlevel features",
    "alloc 4096",
    "sucs",
    "sucs ext",
    "sucs",
    "strata status",
    "locale",
    "vip mount 1 131200 kernel",
    "vip resolve 1",
    "vip index /boot/bootvid.owd 12 3",
    "vip lookup /boot/bootvid.owd",
    "vip lookup /nope",
    "vip verify",
    "fs format OWINIT",
    "fs mount",
    "fs mkdir System",
    "fs create bootvid.owd",
    "fs write bootvid.owd OpenWindows storage live",
    "fs read bootvid.owd",
    "fs list",
    "fs status",
    "fs umount",
    "fs mount",
    "fs read bootvid.owd",
    /* Regression cover for the testing report's findings.  Every line below is
     * asserted by tools/qemu_run.ps1, so a regression in any of them fails
     * `make qemu` instead of only turning up in a manual session:
     *   pwd/cd/ls     navigation commands, which did not exist before;
     *   ls <dir>      lists the named directory and reports a missing one,
     *                 instead of silently printing the CWD;
     *   write/read    the VFS facade, now the same on-disk truth as `fs`;
     *   fs read       cross-check that a file written through the VFS facade is
     *                 visible to the OWFS path (the original two-stack
     *                 divergence: `write` and `fs` could not see each other);
     *   sucs commit   applies the mode staged by `sucs ext` with no reboot;
     *   alloc         succeeds for a real size, refuses an oversized one, and
     *                 rejects a near-UINT64_MAX size instead of wrapping the
     *                 page count to zero;
     *   status        reports the managed arena and firmware RAM separately. */
    "pwd",
    "cd System",
    "pwd",
    "ls",
    "ls /",          /* the path argument lists the named dir, not the CWD */
    "cd ..",
    "pwd",
    "ls /nope",      /* a missing path is reported, not silently the CWD */
    "write interop.txt via-vfs-facade",
    "read interop.txt",
    "fs read interop.txt",
    "sucs commit",
    "sucs",
    "alloc 33554432",
    "alloc 18446744073709551615", /* near-UINT64_MAX must not wrap to 0 pages */
    "date",
    "money 1234.5 USD",
    "regex a.c abc",
    "find interop",
    "hostname",
    "link see https://example.com/a on",
    "status"};

static const uint32_t k_InitScriptCount =
    (uint32_t)(sizeof(k_InitScript) / sizeof(k_InitScript[0]));

/* ------------------------------------------------------------------------- */
/* OWsh object pipeline engine (PowerShell-style: everything is an object).  */
/* Freestanding, fixed-capacity: no heap, deterministic memory.              */
/* ------------------------------------------------------------------------- */
#define OWSH_PROP_MAX 8u
#define OWSH_OBJ_MAX  64u
#define OWSH_STAGE_MAX 8u

typedef struct {
  char name[24];
  char value[128];
  int64_t num;
  bool has_num;
} OwshProp;

typedef struct {
  char type_name[24];
  uint32_t prop_count;
  OwshProp props[OWSH_PROP_MAX];
} OwshObj;

typedef struct {
  OwshObj items[OWSH_OBJ_MAX];
  uint32_t count;
} OwshPipeline;

static void owsh_prop_set_str(OwshObj *o, const char *name, const char *value) {
  OwshProp *p;
  if (!o || !name || !value || o->prop_count >= OWSH_PROP_MAX) return;
  p = &o->props[o->prop_count++];
  ow_memset(p, 0, sizeof(*p));
  ow_strncpy(p->name, name, sizeof(p->name));
  p->name[sizeof(p->name) - 1] = '\0';
  ow_strncpy(p->value, value, sizeof(p->value));
  p->value[sizeof(p->value) - 1] = '\0';
  p->has_num = false;
}
static void owsh_prop_set_int(OwshObj *o, const char *name, int64_t num) {
  char buf[32];
  OwshProp *p;
  if (!o || !name || o->prop_count >= OWSH_PROP_MAX) return;
  p = &o->props[o->prop_count++];
  ow_memset(p, 0, sizeof(*p));
  ow_strncpy(p->name, name, sizeof(p->name));
  p->name[sizeof(p->name) - 1] = '\0';
  /* simple signed decimal */
  {
    uint64_t v = (num < 0) ? (uint64_t)(-(num + 1)) + 1u : (uint64_t)num;
    char tmp[32]; int i = 0, j = 0; bool neg = (num < 0);
    if (v == 0) tmp[i++] = '0';
    while (v > 0 && i < (int)sizeof(tmp) - 2) { tmp[i++] = (char)('0' + (v % 10u)); v /= 10u; }
    if (neg) tmp[i++] = '-';
    while (i > 0 && j < (int)sizeof(buf) - 1) buf[j++] = tmp[--i];
    buf[j] = '\0';
  }
  ow_strncpy(p->value, buf, sizeof(p->value));
  p->value[sizeof(p->value) - 1] = '\0';
  p->num = num;
  p->has_num = true;
}
static const OwshProp *owsh_prop_get(const OwshObj *o, const char *name) {
  uint32_t i;
  if (!o || !name) return (const OwshProp *)0;
  for (i = 0; i < o->prop_count; i++) {
    if (ow_strcmp(o->props[i].name, name) == 0) return &o->props[i];
  }
  return (const OwshProp *)0;
}
static void owsh_pipe_init(OwshPipeline *p) { if (p) p->count = 0; }
static OwshObj *owsh_pipe_add(OwshPipeline *p, const char *type_name) {
  OwshObj *o;
  if (!p || p->count >= OWSH_OBJ_MAX) return (OwshObj *)0;
  o = &p->items[p->count++];
  ow_memset(o, 0, sizeof(*o));
  ow_strncpy(o->type_name, type_name ? type_name : "Object", sizeof(o->type_name));
  o->type_name[sizeof(o->type_name) - 1] = '\0';
  return o;
}

static void owsh_render_list(const OwshPipeline *p) {
  uint32_t i, j;
  if (!p || p->count == 0) { ow_kprintf("(no objects)\r\n"); return; }
  for (i = 0; i < p->count; i++) {
    const OwshObj *o = &p->items[i];
    ow_kprintf("\r\n[%s]\r\n", o->type_name);
    for (j = 0; j < o->prop_count; j++) {
      ow_kprintf("  %-16s : %s\r\n", o->props[j].name, o->props[j].value);
    }
  }
}

static void owsh_render_table(const OwshPipeline *p) {
  uint32_t i, j;
  if (!p || p->count == 0) { ow_kprintf("(no objects)\r\n"); return; }
  /* header from first object */
  {
    const OwshObj *first = &p->items[0];
    for (j = 0; j < first->prop_count; j++) {
      ow_kprintf("%-16s ", first->props[j].name);
    }
    ow_kprintf("\r\n");
    for (j = 0; j < first->prop_count; j++) {
      ow_kprintf("---------------- ");
    }
    ow_kprintf("\r\n");
  }
  for (i = 0; i < p->count; i++) {
    const OwshObj *o = &p->items[i];
    const OwshObj *first = &p->items[0];
    for (j = 0; j < first->prop_count; j++) {
      const OwshProp *prop = owsh_prop_get(o, first->props[j].name);
      ow_kprintf("%-16s ", prop ? prop->value : "");
    }
    ow_kprintf("\r\n");
  }
  ow_kprintf("\r\nCount: %u object(s)\r\n", (unsigned)p->count);
}

static void owsh_trim(char *s) {
  char *start = s;
  char *end;
  size_t len;
  if (!s) return;
  while (*start == ' ' || *start == '\t') start++;
  end = start + ow_strlen(start);
  while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) end--;
  len = (size_t)(end - start);
  if (start != s) {
    size_t i; for (i = 0; i < len; i++) s[i] = start[i];
  }
  s[len] = '\0';
}

/* Split a line into pipeline stages by '|'. Returns stage count. */
static uint32_t owsh_split_pipeline(char *line, char *stages[], uint32_t max_stages) {
  uint32_t count = 0;
  char *p = line;
  if (!line || !stages || max_stages == 0) return 0;
  stages[count++] = p;
  while (*p && count < max_stages) {
    if (*p == '|') {
      *p = '\0';
      stages[count++] = p + 1;
    }
    p++;
  }
  /* trim each stage */
  {
    uint32_t i; for (i = 0; i < count; i++) owsh_trim(stages[i]);
  }
  return count;
}

/* Return the raw remainder of the line after a token (spaces intact). */
static char *shell_tail_after(const char *token) {
  const char *end;
  if (!token)
    return (void *)0;
  end = token + ow_strlen(token);
  if (end < &g_CmdLine[sizeof(g_CmdLine) - 1] && *end == '\0')
    end++;
  return (char *)end;
}

/* Echo accepted text bytes.  OwHalUartWriteChar fans out to serial,
 * VGA mirror, and the SCTS plane exactly once (see hal/htl.c). */
static void shell_echo_bytes(const uint8_t *bytes, size_t length) {
  size_t i;
  for (i = 0u; i < length; i++) {
    OwHalUartWriteChar((char)bytes[i]);
  }
  /* The VGA mirror line-buffers for bidi paragraph resolution (see
   * hal/htl.c); editor echo has no trailing newline, so flush here to
   * keep keystrokes visible on the mirror.  The SCTS plane is fed
   * immediately by the UART fan-out regardless. */
  OwHalVgaFlushLine();
}

/* Editor acceptance of one decoded SUCS codepoint at the cursor.  The
 * line buffer holds SUTF bytes (never partial sequences); backspace
 * deletes the preceding STS grapheme cluster; SCP directives and NUL
 * are refused at ingress.  Returns true when the line was submitted. */
static void shell_memmove_bytes(char *dst, const char *src, size_t n) {
  size_t i;
  if (dst < src) {
    for (i = 0u; i < n; i++) {
      dst[i] = src[i];
    }
  } else {
    for (i = n; i > 0u; i--) {
      dst[i - 1u] = src[i - 1u];
    }
  }
}

static size_t shell_width_of(const uint8_t *bytes, size_t length) {
  size_t width = OwSuperUnicodeTextWidth(bytes, length);
  return width == (size_t)-1 ? 1u : width;
}

static void shell_echo_repeat(char c, size_t count) {
  size_t i;
  for (i = 0u; i < count; i++) {
    OwHalUartWriteChar(c);
  }
}

/* Redraw the tail after an in-place edit at the cursor: tail bytes,
 * then erased-width blanks, then back over both. */
static void shell_redraw_tail(uint32_t cursor, uint32_t len,
                              size_t erased_width) {
  size_t tail_width = shell_width_of((const uint8_t *)g_CmdLine + cursor,
                                     len - cursor);
  shell_echo_bytes((const uint8_t *)g_CmdLine + cursor, len - cursor);
  shell_echo_repeat(' ', erased_width);
  shell_echo_repeat('\b', tail_width + erased_width);
}

static bool shell_accept_cp(uint32_t cp, uint32_t *cursor_io,
                            uint32_t *len_io) {
  uint8_t encoded[6];
  size_t encoded_len = 0u;

  if (cp == '\r' || cp == '\n') {
    shell_echo_bytes((const uint8_t *)"\r\n", 2u);
    return true;
  }
  if (cp == 0u || (cp >= 0x00110000u && cp <= 0x0011FFFFu)) {
    return false;
  }
  /* Any accepted edit abandons history recall position (the recalled
   * text becomes the current line's own content from here on). */
  g_HistNav = -1;
  if (cp == 0x08u || cp == 0x7Fu) {
    if (*cursor_io > 0u) {
      size_t cluster = OwSuperUnicodePrevClusterLength(
          (const uint8_t *)g_CmdLine, *cursor_io);
      size_t width;
      if (cluster == 0u || cluster > *cursor_io) {
        cluster = 1u;
      }
      width = shell_width_of((const uint8_t *)g_CmdLine +
                                 (*cursor_io - (uint32_t)cluster),
                             cluster);
      shell_memmove_bytes(g_CmdLine + (*cursor_io - (uint32_t)cluster),
                          g_CmdLine + *cursor_io,
                          *len_io - *cursor_io);
      *cursor_io -= (uint32_t)cluster;
      *len_io -= (uint32_t)cluster;
      g_CmdLine[*len_io] = '\0';
      shell_echo_repeat('\b', width);
      shell_redraw_tail(*cursor_io, *len_io, width);
    }
    return false;
  }
  if (!OwSuperUnicodeEncodeCp(cp, encoded, sizeof(encoded), &encoded_len)) {
    return false;
  }
  if (*len_io + encoded_len < sizeof(g_CmdLine)) {
    size_t i;
    size_t tail_width = shell_width_of((const uint8_t *)g_CmdLine +
                                           *cursor_io,
                                       *len_io - *cursor_io);
    shell_memmove_bytes(g_CmdLine + *cursor_io + encoded_len,
                        g_CmdLine + *cursor_io, *len_io - *cursor_io);
    for (i = 0u; i < encoded_len; i++) {
      g_CmdLine[*cursor_io + (uint32_t)i] = (char)encoded[i];
    }
    *cursor_io += (uint32_t)encoded_len;
    *len_io += (uint32_t)encoded_len;
    g_CmdLine[*len_io] = '\0';
    shell_echo_bytes(encoded, encoded_len);
    if (*cursor_io < *len_io) {
      shell_echo_bytes((const uint8_t *)g_CmdLine + *cursor_io,
                       *len_io - *cursor_io);
      shell_echo_repeat('\b', tail_width);
    }
  }
  return false;
}

typedef enum {
  SHELL_KEY_LEFT,
  SHELL_KEY_RIGHT,
  SHELL_KEY_WORD_LEFT,
  SHELL_KEY_WORD_RIGHT,
  SHELL_KEY_SENTENCE_LEFT,
  SHELL_KEY_SENTENCE_RIGHT,
  SHELL_KEY_HISTORY_PREV,
  SHELL_KEY_HISTORY_NEXT,
  SHELL_KEY_HOME,
  SHELL_KEY_END,
  SHELL_KEY_DELETE
} shell_key_action_t;

static void shell_history_push(const char *line, uint32_t len) {
  uint32_t i;
  if (len == 0u) {
    return;
  }
  if (g_HistoryCount > 0u &&
      ow_strcmp(g_History[g_HistoryCount - 1u], line) == 0) {
    return;
  }
  if (g_HistoryCount == SHELL_HISTORY_MAX) {
    for (i = 1u; i < SHELL_HISTORY_MAX; i++) {
      ow_memcpy(g_History[i - 1u], g_History[i], sizeof(g_CmdLine));
    }
    g_HistoryCount--;
  }
  ow_memcpy(g_History[g_HistoryCount], line, (size_t)len + 1u);
  g_HistoryCount++;
  g_HistNav = -1;
}

/* Up/Down recall: replace the edited line with the adjacent history
 * entry (or the stashed in-progress line past the newest entry),
 * redrawing over the previous display width. */
static void shell_history_recall(int delta, uint32_t *cursor_io,
                                 uint32_t *len_io) {
  const char *target;
  uint32_t target_len;
  size_t old_width;
  size_t new_width;

  if (g_HistoryCount == 0u) {
    return;
  }
  if (delta < 0) {
    if (g_HistNav < 0) {
      ow_memcpy(g_HistStash, g_CmdLine, (size_t)*len_io + 1u);
      g_HistNav = (int)g_HistoryCount - 1;
    } else if (g_HistNav > 0) {
      g_HistNav--;
    } else {
      return;
    }
  } else {
    if (g_HistNav < 0) {
      return;
    }
    g_HistNav++;
    if (g_HistNav >= (int)g_HistoryCount) {
      g_HistNav = -1;
    }
  }
  target = g_HistNav < 0 ? g_HistStash : g_History[g_HistNav];
  target_len = (uint32_t)ow_strlen(target);
  old_width = shell_width_of((const uint8_t *)g_CmdLine, *len_io);
  shell_echo_repeat('\b',
                    shell_width_of((const uint8_t *)g_CmdLine, *cursor_io));
  ow_memcpy(g_CmdLine, target, (size_t)target_len + 1u);
  *len_io = target_len;
  *cursor_io = target_len;
  shell_echo_bytes((const uint8_t *)g_CmdLine, target_len);
  new_width = shell_width_of((const uint8_t *)g_CmdLine, target_len);
  if (old_width > new_width) {
    shell_echo_repeat(' ', old_width - new_width);
    shell_echo_repeat('\b', old_width - new_width);
  }
}

/* Cursor motion/deletion over STS clusters and SUSCIL word segments. */
static void shell_key_action(shell_key_action_t action, uint32_t *cursor_io,
                             uint32_t *len_io) {
  size_t segment;
  size_t width;

  switch (action) {
  case SHELL_KEY_LEFT:
    if (*cursor_io == 0u) {
      return;
    }
    segment = OwSuperUnicodePrevClusterLength((const uint8_t *)g_CmdLine,
                                              *cursor_io);
    if (segment == 0u || segment > *cursor_io) {
      segment = 1u;
    }
    width = shell_width_of((const uint8_t *)g_CmdLine +
                               (*cursor_io - (uint32_t)segment),
                           segment);
    *cursor_io -= (uint32_t)segment;
    shell_echo_repeat('\b', width);
    return;
  case SHELL_KEY_RIGHT:
    if (*cursor_io >= *len_io) {
      return;
    }
    segment = OwSuperUnicodeNextClusterLength(
        (const uint8_t *)g_CmdLine + *cursor_io, *len_io - *cursor_io);
    if (segment == 0u || *cursor_io + segment > *len_io) {
      segment = 1u;
    }
    shell_echo_bytes((const uint8_t *)g_CmdLine + *cursor_io, segment);
    *cursor_io += (uint32_t)segment;
    return;
  case SHELL_KEY_WORD_LEFT:
    if (*cursor_io == 0u) {
      return;
    }
    segment = OwSuperUnicodePrevWordLength((const uint8_t *)g_CmdLine,
                                           *cursor_io);
    if (segment == 0u || segment > *cursor_io) {
      segment = 1u;
    }
    width = shell_width_of((const uint8_t *)g_CmdLine +
                               (*cursor_io - (uint32_t)segment),
                           segment);
    *cursor_io -= (uint32_t)segment;
    shell_echo_repeat('\b', width);
    return;
  case SHELL_KEY_WORD_RIGHT:
    if (*cursor_io >= *len_io) {
      return;
    }
    segment = OwSuperUnicodeNextWordLength(
        (const uint8_t *)g_CmdLine + *cursor_io, *len_io - *cursor_io);
    if (segment == 0u || *cursor_io + segment > *len_io) {
      segment = 1u;
    }
    shell_echo_bytes((const uint8_t *)g_CmdLine + *cursor_io, segment);
    *cursor_io += (uint32_t)segment;
    return;
  case SHELL_KEY_SENTENCE_LEFT:
    if (*cursor_io == 0u) {
      return;
    }
    segment = OwSuperUnicodePrevSentenceLength((const uint8_t *)g_CmdLine,
                                               *cursor_io);
    if (segment == 0u || segment > *cursor_io) {
      segment = 1u;
    }
    width = shell_width_of((const uint8_t *)g_CmdLine +
                               (*cursor_io - (uint32_t)segment),
                           segment);
    *cursor_io -= (uint32_t)segment;
    shell_echo_repeat('\b', width);
    return;
  case SHELL_KEY_SENTENCE_RIGHT:
    if (*cursor_io >= *len_io) {
      return;
    }
    segment = OwSuperUnicodeNextSentenceLength(
        (const uint8_t *)g_CmdLine + *cursor_io, *len_io - *cursor_io);
    if (segment == 0u || *cursor_io + segment > *len_io) {
      segment = 1u;
    }
    shell_echo_bytes((const uint8_t *)g_CmdLine + *cursor_io, segment);
    *cursor_io += (uint32_t)segment;
    return;
  case SHELL_KEY_HISTORY_PREV:
    shell_history_recall(-1, cursor_io, len_io);
    return;
  case SHELL_KEY_HISTORY_NEXT:
    shell_history_recall(1, cursor_io, len_io);
    return;
  case SHELL_KEY_HOME:
    width = shell_width_of((const uint8_t *)g_CmdLine, *cursor_io);
    *cursor_io = 0u;
    shell_echo_repeat('\b', width);
    return;
  case SHELL_KEY_END:
    shell_echo_bytes((const uint8_t *)g_CmdLine + *cursor_io,
                     *len_io - *cursor_io);
    *cursor_io = *len_io;
    return;
  case SHELL_KEY_DELETE:
    if (*cursor_io >= *len_io) {
      return;
    }
    segment = OwSuperUnicodeNextClusterLength(
        (const uint8_t *)g_CmdLine + *cursor_io, *len_io - *cursor_io);
    if (segment == 0u || *cursor_io + segment > *len_io) {
      segment = 1u;
    }
    width = shell_width_of((const uint8_t *)g_CmdLine + *cursor_io, segment);
    shell_memmove_bytes(g_CmdLine + *cursor_io,
                        g_CmdLine + *cursor_io + segment,
                        *len_io - *cursor_io - segment);
    *len_io -= (uint32_t)segment;
    g_CmdLine[*len_io] = '\0';
    shell_redraw_tail(*cursor_io, *len_io, width);
    return;
  }
}

/* Line input is SuperUnicode text end to end: PS/2 keys resolve through
 * STIM (SUAS-019) into SUTF codepoints, UART bytes decode through the
 * SUTF stream decoder, extended/ANSI cursor keys act on the cursor,
 * and edited text is segmented by STS clusters / SUSCIL word breaks.
 * STIM-sourced codepoints are queued to SUTR-015 inside
 * OwSuperUnicodeInputKeyEvent; UART-sourced ones are queued here. */
static void shell_read_line(void) {
  uint32_t cursor = 0;
  uint32_t len = 0;
  bool submitted = false;
  int esc_state = 0; /* 0 ground, 1 after ESC, 2 in CSI params, 3 in CSI modifiers */
  uint32_t esc_param = 0u;

  OwSuperUnicodeDecodeReset();
  g_CmdLine[0] = '\0';
  while (!submitted) {
    if (OwHalUartCanRead()) {
      uint8_t byte = (uint8_t)OwHalUartReadChar();
      uint32_t cp;

      if (esc_state == 1) {
        esc_state = byte == (uint8_t)'[' ? 2 : 0;
        continue;
      }
      if (esc_state == 2 || esc_state == 3) {
        if (byte >= (uint8_t)'0' && byte <= (uint8_t)'9') {
          if (esc_state == 2) {
            esc_param = esc_param * 10u + (uint32_t)(byte - (uint8_t)'0');
          }
          continue;
        }
        if (esc_state == 2 && byte == (uint8_t)';') {
          esc_state = 3;
          continue;
        }
        esc_state = 0;
        if (byte == (uint8_t)'C') {
          shell_key_action(esc_param >= 5u ? SHELL_KEY_WORD_RIGHT
                                           : SHELL_KEY_RIGHT,
                           &cursor, &len);
        } else if (byte == (uint8_t)'D') {
          shell_key_action(esc_param >= 5u ? SHELL_KEY_WORD_LEFT
                                           : SHELL_KEY_LEFT,
                           &cursor, &len);
        } else if (byte == (uint8_t)'A') {
          shell_key_action(esc_param >= 5u ? SHELL_KEY_SENTENCE_LEFT
                                           : SHELL_KEY_HISTORY_PREV,
                           &cursor, &len);
        } else if (byte == (uint8_t)'B') {
          shell_key_action(esc_param >= 5u ? SHELL_KEY_SENTENCE_RIGHT
                                           : SHELL_KEY_HISTORY_NEXT,
                           &cursor, &len);
        } else if (byte == (uint8_t)'H') {
          shell_key_action(SHELL_KEY_HOME, &cursor, &len);
        } else if (byte == (uint8_t)'F') {
          shell_key_action(SHELL_KEY_END, &cursor, &len);
        } else if (byte == (uint8_t)'~') {
          if (esc_param == 3u) {
            shell_key_action(SHELL_KEY_DELETE, &cursor, &len);
          } else if (esc_param == 1u || esc_param == 7u) {
            shell_key_action(SHELL_KEY_HOME, &cursor, &len);
          } else if (esc_param == 4u || esc_param == 8u) {
            shell_key_action(SHELL_KEY_END, &cursor, &len);
          }
        }
        continue;
      }
      if (byte == 0x1Bu) {
        esc_state = 1;
        esc_param = 0u;
        continue;
      }
      if (OwSuperUnicodeDecodeByte(byte, &cp)) {
        (void)OwSuperUnicodeInputPush(cp);
        submitted = shell_accept_cp(cp, &cursor, &len);
      }
      continue;
    }
    if (OwHalKbdCanRead()) {
      OW_KBD_EVENT ev;
      uint8_t out[16];
      size_t out_len = 0u;
      size_t i;

      if (!OwHalKbdReadEvent(&ev)) {
        continue;
      }
      if ((ev.keycode & 0x8000u) != 0u) {
        /* Extended keys are editor actions, not text. */
        if (ev.action != OW_KBD_ACT_RELEASE) {
          uint32_t make = ev.keycode & 0xFFu;
          bool ctrl = (ev.modifiers & OW_KBD_MOD_CTRL) != 0u;
          if (make == 0x4Bu) {
            shell_key_action(ctrl ? SHELL_KEY_WORD_LEFT : SHELL_KEY_LEFT,
                             &cursor, &len);
          } else if (make == 0x4Du) {
            shell_key_action(ctrl ? SHELL_KEY_WORD_RIGHT : SHELL_KEY_RIGHT,
                             &cursor, &len);
          } else if (make == 0x48u) {
            shell_key_action(ctrl ? SHELL_KEY_SENTENCE_LEFT
                                  : SHELL_KEY_HISTORY_PREV,
                             &cursor, &len);
          } else if (make == 0x50u) {
            shell_key_action(ctrl ? SHELL_KEY_SENTENCE_RIGHT
                                  : SHELL_KEY_HISTORY_NEXT,
                             &cursor, &len);
          } else if (make == 0x47u) {
            shell_key_action(SHELL_KEY_HOME, &cursor, &len);
          } else if (make == 0x4Fu) {
            shell_key_action(SHELL_KEY_END, &cursor, &len);
          } else if (make == 0x53u) {
            shell_key_action(SHELL_KEY_DELETE, &cursor, &len);
          }
        }
        continue;
      }
      if (!OwSuperUnicodeInputKeyEvent(ev.keycode, ev.modifiers, ev.action,
                                       out, sizeof(out), &out_len)) {
        continue;
      }
      for (i = 0u; i < out_len && !submitted; i++) {
        uint32_t cp;
        if (OwSuperUnicodeDecodeByte(out[i], &cp)) {
          submitted = shell_accept_cp(cp, &cursor, &len);
        }
      }
      continue;
    }
  }
  g_CmdLine[len] = '\0';
  shell_history_push(g_CmdLine, len);
  if (!OwSuperUnicodeValidateSutf((const uint8_t *)g_CmdLine, len)) {
    ow_kprintf("shell: malformed SUTF command rejected\r\n");
    g_CmdLine[0] = '\0';
  }
}

OW_STATUS OwShellInitialize(void) {
  /* Auto-detect the PS/2 keyboard; UART remains the fallback input. */
  (void)OwHalKbdInitialize();
  g_CwdInode = OwFsOwfsRootInode();
  ow_memcpy(g_CwdPath, "/", 2);
  return OW_SUCCESS;
}

void OwShellPrintBanner(void) {
  ow_kprintf("\r\n");
  ow_kprintf("================================================================="
             "=======\r\n");
  ow_kprintf("  OWsh - OpenWindows Shell (PowerShell-style, Ring 0)\r\n");
  ow_kprintf("  Everything is an object.  Type 'help' for the command list.\r\n");
  ow_kprintf("  PowerShell-style aliases: Get-Help, Get-Status, Get-ChildItem, Set-Location, ...\r\n");
  ow_kprintf("================================================================="
             "=======\r\n");
}

void OwShellPrintHelp(void) {
  ow_kprintf("OWsh commands (PowerShell-style, Verb-Noun). Legacy names also accepted.\r\n");
  ow_kprintf("Object pipeline: cmdlet | Where-Object Prop Value | Select-Object P1,P2 | Format-Table/List\r\n");
  ow_kprintf("\r\n");
  ow_kprintf("  Get-Help                 (help, ?)          Show this command list\r\n");
  ow_kprintf("  Get-Status               (status)           Show system/object state\r\n");
  ow_kprintf("  Get-Runlevel             (runlevel)         Show current runlevel & config\r\n");
  ow_kprintf("  Get-Runlevel list        (runlevel list)    List runlevel profiles (-6..6)\r\n");
  ow_kprintf("  Get-Runlevel features    (runlevel features) Show armed feature set\r\n");
  ow_kprintf("  runlevel set <n>                           Switch runlevel (-6..6)\r\n");
  ow_kprintf("  alloc <size>                               Allocate kernel frame pages (4 KiB)\r\n");
  ow_kprintf("  load <path> <tier>                         Load driver (1/2/3)\r\n");
  ow_kprintf("  Get-Location             (pwd, gl)          Print working directory object\r\n");
  ow_kprintf("  Set-Location <path>      (cd, sl)           Change working directory\r\n");
  ow_kprintf("  Get-ChildItem [dir]      (ls, dir, gci)     List directory entries\r\n");
  ow_kprintf("  Set-Content <name> <txt> (write, sc)        Write file content (VFS)\r\n");
  ow_kprintf("  Get-Content <name>       (read, gc, cat)    Read file content (VFS)\r\n");
  ow_kprintf("  route <hex>                                Query route table\r\n");
  ow_kprintf("  sucs [base|ext|commit]                     Show/stage/apply SUCS mode\r\n");
  ow_kprintf("  oktp                                       Show SuperUnicode OKTP profile\r\n");
  ow_kprintf("  locale [tag]                               Show/set SUSCIL locale (SLDF)\r\n");
  ow_kprintf("  strata <cmd>                               STRATA status|branch|checkout|...\r\n");
  ow_kprintf("  Get-Char <name>          (char)             Resolve named char sequence\r\n");
  ow_kprintf("  Select-String <pat> <txt>(regex)            SUSCIL regex test (SRE)\r\n");
  ow_kprintf("  find <pattern>                             Regex-filtered CWD listing\r\n");
  ow_kprintf("  Get-Date                 (date)             SUSCIL date/time\r\n");
  ow_kprintf("  Format-Money <amt> [ccy] (money)            SUSCIL currency formatting\r\n");
  ow_kprintf("  fold <text>                                Transliteration fold (SUSICL)\r\n");
  ow_kprintf("  Get-Hostname [name]      (hostname)         Show/set SIDN-validated hostname\r\n");
  ow_kprintf("  link <text>                                SULDF link scan\r\n");
  ow_kprintf("  Get-Vip mount|resolve|index|lookup|verify  (vip ...) UniVIP/FVIP ops\r\n");
  ow_kprintf("  Get-Fs format|mount|umount|mkdir|create|write|read|list|status (fs ...)\r\n");
  ow_kprintf("  Invoke-Trap <vector>     (trap)             CPU exception trap (diagnostic)\r\n");
  ow_kprintf("  nuke <hex>                                 Manual KeDropBanHammer\r\n");
  ow_kprintf("  Get-Acpi                 (acpi)             Show ACPI firmware-table status\r\n");
  ow_kprintf("  Clear-Host               (clear, cls)       Clear screen\r\n");
  ow_kprintf("  Stop-Computer            (shutdown)         RC shutdown then ACPI S5 power-off\r\n");
  ow_kprintf("  Restart-Computer         (reboot)           RC shutdown then software reset\r\n");
  ow_kprintf("  Exit-Shell               (exit, quit)       Exit OWsh / shutdown kernel\r\n");
  ow_kprintf("================================================================="
             "=======\r\n\r\n");
}

static void execute_trap(const char *name, uint32_t vector, const char *desc) {
  /* This command exists to *drive* the fatal-fault path on demand so the crash
   * screen, the SMP IPI halt and the halt record can be inspected.  It is a
   * simulation, not evidence that the kernel cannot survive a fault: faults
   * raised by CPL3 code are demand-paged and resumed (see the "[PF] RESOLVED"
   * lines), and this command says so before it halts the shell. */
  ow_kprintf("[TRAP] diagnostic only - injecting Vector %u on purpose to show "
             "the fatal-fault path\r\n", vector);
  ow_kprintf("[TRAP] CPU Hardware Exception Vector %u (%s): %s\r\n", vector,
             name, desc);
  OwHalCrashScreen(name, vector);
  ow_kprintf("\r\nCRITICAL ERROR CODE: U+%08X (%s)\r\n", (unsigned)vector,
             name);
  ow_kprintf("COMPONENT: CPU Interrupt & Trap Gateway\r\n");
  ow_kprintf("REASON: %s\r\n", desc);
  ow_kprintf("STATE DUMP: Registers frozen. SMP cores halted via IPI.\r\n");
  OwHalSmpHaltIPI();
  g_ShellRunning = false;
}

/* Resolve a '/'-separated path against a base directory (or from root when it
 * starts with '/'), walking each component through the OWFS catalog.  The result
 * is written to the caller's out parameters and the shell's current directory is
 * left untouched, so `cd` (which commits the result) and `ls <dir>` (which only
 * reads it) share one resolver.  ".." uses the inode's recorded parent.  Returns
 * false when any component is missing or is not a catalog. */
static bool shell_resolve_path(uint32_t base_inode, const char *base_path,
                               const char *path, uint32_t *out_inode,
                               char *out_path, size_t out_cap) {
  uint32_t inode = base_inode;
  char newpath[sizeof(g_CwdPath)];
  const char *p = path;

  if (!path || *path == '\0' || !out_inode || !out_path || out_cap == 0u)
    return false;

  ow_strncpy(newpath, base_path ? base_path : "/", sizeof(newpath));
  newpath[sizeof(newpath) - 1] = '\0';

  if (*p == '/') {
    inode = OwFsOwfsRootInode();
    ow_strncpy(newpath, "/", sizeof(newpath));
    while (*p == '/')
      p++;
  }

  while (*p) {
    const char *slash = ow_strchr(p, '/');
    size_t len = slash ? (size_t)(slash - p) : ow_strlen(p);
    char comp[128];
    uint32_t next = 0;
    bool is_dir = false;

    if (len == 0) { /* collapse runs of '/' */
      p++;
      continue;
    }
    if (len >= sizeof(comp))
      return false;

    ow_memcpy(comp, p, len);
    comp[len] = '\0';

    if (ow_strcmp(comp, ".") == 0) {
      /* no-op */
    } else if (ow_strcmp(comp, "..") == 0) {
      uint32_t parent = inode;
      if (ow_status_success(OwFsOwfsGetParent(inode, &parent)) &&
          parent != inode) {
        inode = parent;
      } else {
        inode = OwFsOwfsRootInode();
      }
      /* Trim the last component from the rendered path. */
      {
        char *last = newpath + ow_strlen(newpath);
        while (last > newpath && *(last - 1) != '/')
          last--;
        if (last > newpath)
          last--;
        *last = '\0';
        if (newpath[0] == '\0')
          ow_strncpy(newpath, "/", sizeof(newpath));
      }
    } else {
      if (!ow_status_success(OwFsOwfsLookupIn(inode, comp, &next, &is_dir)) ||
          !is_dir)
        return false;
      if (ow_strcmp(newpath, "/") == 0) {
        if (ow_strlen(comp) + 2 > sizeof(newpath))
          return false;
        ow_memcpy(newpath + 1, comp, ow_strlen(comp) + 1);
      } else {
        size_t cur = ow_strlen(newpath);
        size_t n = ow_strlen(comp);
        if (cur + 1 + n + 1 > sizeof(newpath))
          return false;
        newpath[cur] = '/';
        ow_memcpy(newpath + cur + 1, comp, n + 1);
      }
      inode = next;
    }
    p += len;
  }

  ow_strncpy(out_path, newpath, out_cap);
  out_path[out_cap - 1] = '\0';
  *out_inode = inode;
  return true;
}

/* Change the shell's current directory by resolving `path` against it.  Leaves
 * the CWD untouched when the path does not resolve. */
static bool shell_cd_apply(const char *path) {
  uint32_t inode;
  char newpath[sizeof(g_CwdPath)];

  if (!shell_resolve_path(g_CwdInode, g_CwdPath, path, &inode, newpath,
                          sizeof(newpath)))
    return false;

  g_CwdInode = inode;
  ow_strncpy(g_CwdPath, newpath, sizeof(g_CwdPath));
  g_CwdPath[sizeof(g_CwdPath) - 1] = '\0';
  return true;
}

/* Execute one pipeline stage. Returns true if handled. */
static bool owsh_exec_stage(const char *stage, OwshPipeline *in, OwshPipeline *out, bool is_last) {
  char buf[256];
  char *cmd;
  char *arg1;
  char *arg2;
  uint32_t i;
  if (!stage || !out) return false;
  owsh_pipe_init(out);
  ow_strncpy(buf, stage, sizeof(buf));
  buf[sizeof(buf) - 1] = '\0';
  owsh_trim(buf);
  if (buf[0] == '\0') return true;
  cmd = ow_strtok(buf, " ");
  if (!cmd) return true;
  /* normalize aliases for pipeline use */
  if (ow_strcmp(cmd, "Get-Status") == 0) cmd = "status";
  else if (ow_strcmp(cmd, "Get-Location") == 0 || ow_strcmp(cmd, "gl") == 0 || ow_strcmp(cmd, "pwd") == 0) cmd = "pwd";
  else if (ow_strcmp(cmd, "Get-ChildItem") == 0 || ow_strcmp(cmd, "gci") == 0 || ow_strcmp(cmd, "ls") == 0 || ow_strcmp(cmd, "dir") == 0) cmd = "ls";
  else if (ow_strcmp(cmd, "Get-Date") == 0) cmd = "date";
  else if (ow_strcmp(cmd, "Get-Acpi") == 0) cmd = "acpi";
  else if (ow_strcmp(cmd, "Get-Runlevel") == 0) cmd = "runlevel";
  else if (ow_strcmp(cmd, "ft") == 0) cmd = "Format-Table";
  else if (ow_strcmp(cmd, "fl") == 0) cmd = "Format-List";
  else if (ow_strcmp(cmd, "select") == 0) cmd = "Select-Object";
  else if (ow_strcmp(cmd, "where") == 0 || ow_strcmp(cmd, "?") == 0) cmd = "Where-Object";
  else if (ow_strcmp(cmd, "oh") == 0) cmd = "Out-Host";

  /* formatters / consumers */
  if (ow_strcmp(cmd, "Format-Table") == 0) { owsh_render_table(in); return true; }
  if (ow_strcmp(cmd, "Format-List") == 0) { owsh_render_list(in); return true; }
  if (ow_strcmp(cmd, "Out-Host") == 0) { owsh_render_table(in); return true; }
  if (ow_strcmp(cmd, "Select-Object") == 0) {
    /* Select-Object PropA,PropB or single prop; projects properties */
    arg1 = ow_strtok((void *)0, " ");
    if (!arg1) { *out = *in; return true; }
    for (i = 0; i < in->count && out->count < OWSH_OBJ_MAX; i++) {
      OwshObj *src = &in->items[i];
      OwshObj *dst = owsh_pipe_add(out, src->type_name);
      char propsel[128];
      char *pname;
      if (!dst) break;
      ow_strncpy(propsel, arg1, sizeof(propsel)); propsel[sizeof(propsel)-1] = '\0';
      pname = ow_strtok(propsel, ",");
      while (pname) {
        const OwshProp *p = owsh_prop_get(src, pname);
        if (p) {
          if (p->has_num) owsh_prop_set_int(dst, p->name, p->num);
          else owsh_prop_set_str(dst, p->name, p->value);
        }
        pname = ow_strtok((void *)0, ",");
      }
      if (dst->prop_count == 0) { /* fallback: copy whole object */ *dst = *src; }
    }
    return true;
  }
  if (ow_strcmp(cmd, "Where-Object") == 0) {
    /* Where-Object Name Value  (simple equality) */
    arg1 = ow_strtok((void *)0, " ");
    arg2 = ow_strtok((void *)0, " ");
    if (!arg1 || !arg2) { *out = *in; return true; }
    for (i = 0; i < in->count && out->count < OWSH_OBJ_MAX; i++) {
      const OwshProp *p = owsh_prop_get(&in->items[i], arg1);
      if (p && ow_strcmp(p->value, arg2) == 0) {
        out->items[out->count++] = in->items[i];
      }
    }
    return true;
  }

  /* producers (emit objects) */
  if (ow_strcmp(cmd, "status") == 0) {
    OwshObj *o = owsh_pipe_add(out, "SystemStatus");
    uint64_t fwb = OwMemFirmwareBytes();
    if (!o) return true;
    owsh_prop_set_int(o, "KernelPagesUsed", (int64_t)OwMemPagesUsed());
    owsh_prop_set_int(o, "KernelPagesTotal", (int64_t)OwMemPagesTotal());
    owsh_prop_set_int(o, "FirmwareMiB", (int64_t)(fwb / (1024ULL * 1024ULL)));
    owsh_prop_set_str(o, "VfsPrimary", OwVfsIsPrimaryMounted() ? "Mounted" : "NotMounted");
    owsh_prop_set_str(o, "VfsSecure", OwVfsIsSecureMounted() ? "Mounted" : "NotMounted");
    owsh_prop_set_str(o, "Cwd", g_CwdPath);
    if (is_last) owsh_render_table(out);
    return true;
  }
  if (ow_strcmp(cmd, "pwd") == 0) {
    OwshObj *o = owsh_pipe_add(out, "PathInfo");
    if (!o) return true;
    owsh_prop_set_str(o, "Path", g_CwdPath);
    owsh_prop_set_int(o, "Inode", (int64_t)g_CwdInode);
    if (is_last) owsh_render_table(out);
    return true;
  }
  if (ow_strcmp(cmd, "runlevel") == 0) {
    arg1 = ow_strtok((void *)0, " ");
    if (!arg1 || ow_strcmp(arg1, "status") == 0) {
      const OW_RUNLEVEL_DEF *rl = OwRunlevelCurrent();
      OwshObj *o = owsh_pipe_add(out, "Runlevel");
      if (!o) return true;
      owsh_prop_set_int(o, "Level", rl ? (int64_t)rl->Level : 0);
      owsh_prop_set_str(o, "Name", rl ? rl->Name : "?");
      owsh_prop_set_int(o, "Target", (int64_t)OwRunlevelGetTarget());
      owsh_prop_set_int(o, "Transitions", (int64_t)OwRunlevelTransitions());
      if (is_last) owsh_render_table(out);
      return true;
    }
    return false; /* let legacy handle list/features/set */
  }
  if (ow_strcmp(cmd, "acpi") == 0) {
    OwshObj *o = owsh_pipe_add(out, "AcpiStatus");
    if (!o) return true;
    owsh_prop_set_str(o, "Present", "SeeAcpi"); /* detailed ACPI handled by legacy */
    /* fallback to legacy output for now by not claiming if not piped into formatter */
    (void)o; out->count = 0; return false;
  }
  if (ow_strcmp(cmd, "date") == 0) {
    /* let legacy handler print; no structured object source yet */
    return false;
  }
  if (ow_strcmp(cmd, "ls") == 0) {
    /* enumerate directory into objects */
    char *target = ow_strtok((void *)0, " ");
    uint32_t inode = g_CwdInode;
    char path[sizeof(g_CwdPath)];
    OW_STATUS lst;
    uint32_t count = 0;
    ow_strncpy(path, g_CwdPath, sizeof(path)); path[sizeof(path)-1] = '\0';
    if (target && !shell_resolve_path(g_CwdInode, g_CwdPath, target, &inode, path, sizeof(path))) {
      ow_kprintf("[FS] ls '%s': no such directory\r\n", target);
      return true;
    }
    /* We can get count via OwFsOwfsListIn (prints as side effect in legacy), so use status/legacy if not safe.
       Instead emit one directory object and fall back to legacy for full listing to avoid duplicate prints. */
    lst = OwFsOwfsListIn(inode, &count);
    if (ow_status_success(lst)) {
      OwshObj *o = owsh_pipe_add(out, "DirectoryListing");
      if (o) {
        owsh_prop_set_str(o, "Path", path);
        owsh_prop_set_int(o, "Entries", (int64_t)count);
        owsh_prop_set_int(o, "Inode", (int64_t)inode);
      }
      /* also print legacy line for compatibility */
      ow_kprintf("[FS] %s: %u entr%s\r\n", path, count, count == 1u ? "y" : "ies");
      if (is_last && out->count > 0) { /* object already represented by printed line; don't double-render */ }
      out->count = 0; /* keep legacy-visible */
      return true;
    }
    ow_kprintf("[FS] ls %s: FAILED (code 0x%X)\r\n", path, (unsigned int)lst);
    return true;
  }

  return false; /* not handled here; legacy dispatch may handle */
}

/* Run a command line through the pipeline engine. Returns true if handled. */
static bool owsh_run_pipeline(char *line) {
  char *stages[OWSH_STAGE_MAX];
  uint32_t n;
  uint32_t i;
  OwshPipeline pipes[2];
  uint32_t cur = 0;
  bool has_pipe = false;
  char *p;
  if (!line) return false;
  for (p = line; *p; p++) { if (*p == '|') { has_pipe = true; break; } }
  if (!has_pipe) return false; /* no pipeline => legacy path */

  n = owsh_split_pipeline(line, stages, OWSH_STAGE_MAX);
  owsh_pipe_init(&pipes[0]);
  owsh_pipe_init(&pipes[1]);
  for (i = 0; i < n; i++) {
    OwshPipeline *in = &pipes[cur];
    OwshPipeline *out = &pipes[cur ^ 1u];
    bool is_last = (i + 1u == n);
    if (!owsh_exec_stage(stages[i], in, out, is_last)) {
      /* unknown stage in pipeline: warn and stop */
      ow_kprintf("[OWSH] pipeline stage not supported as object cmdlet: %s\r\n", stages[i]);
      return true;
    }
    cur ^= 1u;
  }
  /* if last stage produced objects but didn't render (e.g. piped to nothing), render table */
  if (pipes[cur].count > 0) {
    owsh_render_table(&pipes[cur]);
  }
  return true;
}

OW_STATUS OwShellRun(void) {
  g_ShellRunning = true;
  g_AutoIdx = 0;

  OwShellPrintBanner();
  OwShellPrintHelp();

  while (g_ShellRunning) {
    /* Kernel auto-init: at full-feature runlevels the init script
     * ("ow-krnl> ..." echoed straight from source) runs the boot
     * diagnostics themselves. Recovery levels skip it and drop
     * straight to the interactive prompt. */
    if (g_AutoIdx < k_InitScriptCount) {
      int full = OwRunlevelRequires(OW_RUNLVL_F_VFS) &&
                 OwRunlevelRequires(OW_RUNLVL_F_VIP) &&
                 OwRunlevelRequires(OW_RUNLVL_F_NETWORK);
      if (!full) {
        g_AutoIdx = k_InitScriptCount;
        continue;
      }
      ow_kprintf("PS OW:%s> %s\r\n", g_CwdPath, k_InitScript[g_AutoIdx]);
      if (ow_strlen(k_InitScript[g_AutoIdx]) < sizeof(g_CmdLine)) {
        ow_memcpy(g_CmdLine, k_InitScript[g_AutoIdx],
                  ow_strlen(k_InitScript[g_AutoIdx]) + 1);
      }
      g_AutoIdx++;
    } else {
      ow_kprintf("PS OW:%s> ", g_CwdPath);
      OwHalVgaFlushLine();
      shell_read_line();
    }

    if (ow_strlen(g_CmdLine) == 0)
      continue;

    {
      char *cmd;
      /* Pipeline path: if the line contains '|', run the object pipeline engine. */
      {
        bool has_pipe = false;
        const char *pp;
        for (pp = g_CmdLine; *pp; pp++) { if (*pp == '|') { has_pipe = true; break; } }
        if (has_pipe) {
          char pipebuf[512];
          ow_strncpy(pipebuf, g_CmdLine, sizeof(pipebuf));
          pipebuf[sizeof(pipebuf) - 1] = '\0';
          if (owsh_run_pipeline(pipebuf)) continue;
          /* if not handled, fall through to legacy (shouldn't happen) */
        }
      }

      cmd = ow_strtok(g_CmdLine, " ");
      if (!cmd)
        continue;

      /* OWsh PowerShell-style aliases (canonical dispatch remains below).
       * Everything is an object: Verb-Noun names are first-class. */
      if (ow_strcmp(cmd, "Get-Help") == 0 || ow_strcmp(cmd, "?") == 0) cmd = "help";
      else if (ow_strcmp(cmd, "Get-Status") == 0 || ow_strcmp(cmd, "Show-Status") == 0) cmd = "status";
      else if (ow_strcmp(cmd, "Get-Location") == 0 || ow_strcmp(cmd, "gl") == 0 || ow_strcmp(cmd, "pwd") == 0) cmd = "pwd";
      else if (ow_strcmp(cmd, "Set-Location") == 0 || ow_strcmp(cmd, "sl") == 0 || ow_strcmp(cmd, "chdir") == 0) cmd = "cd";
      else if (ow_strcmp(cmd, "Get-ChildItem") == 0 || ow_strcmp(cmd, "gci") == 0 || ow_strcmp(cmd, "ls") == 0 || ow_strcmp(cmd, "dir") == 0) cmd = "ls";
      else if (ow_strcmp(cmd, "Get-Content") == 0 || ow_strcmp(cmd, "gc") == 0 || ow_strcmp(cmd, "cat") == 0 || ow_strcmp(cmd, "type") == 0) cmd = "read";
      else if (ow_strcmp(cmd, "Set-Content") == 0 || ow_strcmp(cmd, "sc") == 0) cmd = "write";
      else if (ow_strcmp(cmd, "New-Item") == 0 || ow_strcmp(cmd, "ni") == 0) cmd = "fs";
      else if (ow_strcmp(cmd, "Get-Date") == 0) cmd = "date";
      else if (ow_strcmp(cmd, "Clear-Host") == 0 || ow_strcmp(cmd, "cls") == 0 || ow_strcmp(cmd, "clear") == 0) cmd = "clear";
      else if (ow_strcmp(cmd, "Get-Runlevel") == 0) cmd = "runlevel";
      else if (ow_strcmp(cmd, "Get-Acpi") == 0) cmd = "acpi";
      else if (ow_strcmp(cmd, "Stop-Computer") == 0 || ow_strcmp(cmd, "shutdown") == 0 || ow_strcmp(cmd, "poweroff") == 0) cmd = "shutdown";
      else if (ow_strcmp(cmd, "Restart-Computer") == 0 || ow_strcmp(cmd, "reboot") == 0) cmd = "reboot";
      else if (ow_strcmp(cmd, "Invoke-Trap") == 0) cmd = "trap";
      else if (ow_strcmp(cmd, "Get-Vip") == 0) cmd = "vip";
      else if (ow_strcmp(cmd, "Get-Volume") == 0 || ow_strcmp(cmd, "Get-Fs") == 0) cmd = "fs";
      else if (ow_strcmp(cmd, "Resolve-Char") == 0 || ow_strcmp(cmd, "Get-Char") == 0) cmd = "char";
      else if (ow_strcmp(cmd, "Find-String") == 0 || ow_strcmp(cmd, "Select-String") == 0) cmd = "regex";
      else if (ow_strcmp(cmd, "Get-Money") == 0 || ow_strcmp(cmd, "Format-Money") == 0) cmd = "money";
      else if (ow_strcmp(cmd, "Get-Hostname") == 0 || ow_strcmp(cmd, "Set-Hostname") == 0) cmd = "hostname";
      else if (ow_strcmp(cmd, "Exit-Shell") == 0 || ow_strcmp(cmd, "quit") == 0) cmd = "exit";

      if (ow_strcmp(cmd, "help") == 0) {
        OwShellPrintHelp();
      } else if (ow_strcmp(cmd, "clear") == 0) {
        /* Clear screen (ANSI) + home; keep prompt pwsh-style. */
        ow_kprintf("\x1b[2J\x1b[H");
      } else if (ow_strcmp(cmd, "exit") == 0) {
        ow_kprintf("[SHUTDOWN] Exiting...\r\n");
        g_ShellRunning = false;
      } else if (ow_strcmp(cmd, "status") == 0) {
        uint64_t fwb = OwMemFirmwareBytes();
        ow_kprintf("--- SYSTEM STATUS ---\r\n");
        ow_kprintf("Memory (kernel pool): %u / %u pages used (%u MiB 4-KiB "
                   "arena)\r\n",
                   OwMemPagesUsed(), OwMemPagesTotal(),
                   (unsigned)(((uint64_t)OwMemPagesTotal() * OW_PAGE_SIZE) /
                              (1024ULL * 1024ULL)));
        if (fwb != 0u) {
          ow_kprintf("Memory (firmware):    %llu MiB reported by the "
                     "bootloader (%u 4-KiB pages, not managed)\r\n",
                     (unsigned long long)(fwb / (1024ULL * 1024ULL)),
                     OwMemFirmwarePages());
        } else {
          ow_kprintf("Memory (firmware):    unknown (no bootloader memory "
                     "map)\r\n");
        }
        ow_kprintf("VFS Primary:   %s (OWFS)\r\n",
                   OwVfsIsPrimaryMounted() ? "MOUNTED" : "NOT MOUNTED");
        ow_kprintf("VFS Secure:    %s (USFS)\r\n",
                   OwVfsIsSecureMounted() ? "MOUNTED" : "NOT MOUNTED");
        ow_kprintf("CWD:           %s\r\n", g_CwdPath);
      } else if (ow_strcmp(cmd, "pwd") == 0 || ow_strcmp(cmd, "cwd") == 0) {
        ow_kprintf("%s\r\n", g_CwdPath);
      } else if (ow_strcmp(cmd, "ls") == 0 || ow_strcmp(cmd, "dir") == 0) {
        /* Optional directory argument: `ls` lists the CWD, `ls <dir>` lists the
         * named directory.  The argument used to be parsed and then ignored, so
         * `ls /missing` silently printed the CWD; now it resolves the path and
         * reports a miss instead. */
        char *target = ow_strtok((void *)0, " ");
        uint32_t inode = g_CwdInode;
        char path[sizeof(g_CwdPath)];
        ow_strncpy(path, g_CwdPath, sizeof(path));
        path[sizeof(path) - 1] = '\0';
        if (target &&
            !shell_resolve_path(g_CwdInode, g_CwdPath, target, &inode, path,
                                sizeof(path))) {
          ow_kprintf("[FS] ls '%s': no such directory\r\n", target);
        } else {
          uint32_t count = 0;
          OW_STATUS lst = OwFsOwfsListIn(inode, &count);
          if (ow_status_success(lst)) {
            ow_kprintf("[FS] %s: %u entr%s\r\n", path, count,
                       count == 1u ? "y" : "ies");
          } else {
            ow_kprintf("[FS] ls %s: FAILED (code 0x%X)\r\n", path,
                       (unsigned int)lst);
          }
        }
      } else if (ow_strcmp(cmd, "cd") == 0) {
        char *target = ow_strtok((void *)0, " ");
        if (!target) {
          ow_kprintf("%s\r\n", g_CwdPath);
        } else if (shell_cd_apply(target)) {
          ow_kprintf("[FS] cd: %s\r\n", g_CwdPath);
        } else {
          ow_kprintf("[FS] cd: '%s': no such directory\r\n", target);
        }
      } else if (ow_strcmp(cmd, "runlevel") == 0) {
        char *sub = ow_strtok((void *)0, " ");
        const OW_RUNLEVEL_DEF *rl = OwRunlevelCurrent();
        if (!sub || ow_strcmp(sub, "status") == 0) {
          if (rl) {
            ow_kprintf("[RUNLVL] current=%d (%s) target=%d transitions=%u\r\n",
                       rl->Level, rl->Name, OwRunlevelGetTarget(),
                       OwRunlevelTransitions());
            ow_kprintf("[RUNLVL] config: verbosity=%u watchdogMs=%u heapKB=%u "
                       "maxHandles=%u\r\n",
                       rl->LogVerbosity, rl->WatchdogMs, rl->HeapBudgetKB,
                       rl->MaxHandles);
          }
          OwRunlevelPrintFeatures();
        } else if (ow_strcmp(sub, "list") == 0) {
          OwRunlevelPrintTable();
        } else if (ow_strcmp(sub, "features") == 0) {
          OwRunlevelPrintFeatures();
        } else if (ow_strcmp(sub, "set") == 0) {
          char *n = ow_strtok((void *)0, " ");
          int32_t level;
          OW_STATUS rst;
          if (!n) {
            ow_kprintf("Usage: runlevel set <-6..6>\r\n");
            continue;
          }
          level = (int32_t)ow_atoi(n);
          rst = OwRunlevelSet(level);
          ow_kprintf("[RUNLVL] set %d: %s\r\n", level,
                     ow_status_success(rst) ? "accepted" : "rejected");
        } else {
          ow_kprintf("Usage: runlevel [status|list|features|set <level>]\r\n");
        }
      } else if (ow_strcmp(cmd, "alloc") == 0) {
        char *size_str = ow_strtok((void *)0, " ");
        uint64_t size;
        uint64_t want;
        uint32_t pages;
        uint32_t used;
        uint32_t total;
        uint32_t free_pages;
        uint64_t addr;
        if (!size_str) {
          ow_kprintf("Usage: alloc <bytes>\r\n");
          continue;
        }
        size = ow_strtoull(size_str, (void *)0, 10);
        if (size == 0u) {
          ow_kprintf("[FAIL] alloc: size must be greater than zero\r\n");
          continue;
        }
        /* Rounding up adds (OW_PAGE_SIZE - 1).  Reject sizes where that would
         * wrap before computing the page count: for a near-UINT64_MAX request
         * `size + 4095` wraps to a tiny value, `want` becomes zero, and the
         * allocator reports a bogus zero-page "frame allocator refused" instead
         * of the honest "too large". */
        if (size > (uint64_t)-1 - (uint64_t)(OW_PAGE_SIZE - 1u)) {
          ow_kprintf("[FAIL] alloc %llu bytes: request is too large to size\r\n",
                     (unsigned long long)size);
          continue;
        }
        /* The shell runs at Ring 0, so it takes frames straight from the
         * kernel's own frame arena.  It deliberately does NOT go through
         * OW_SYS_ALLOC: that syscall allocates a private page inside a CPL3
         * process's address space and has no meaning for a caller with no
         * process (which is why every `alloc` used to be rejected). */
        want = (size + (OW_PAGE_SIZE - 1u)) / OW_PAGE_SIZE;
        used = OwMemPagesUsed();
        total = OwMemPagesTotal();
        free_pages = (used < total) ? (total - used) : 0u;
        if (want > (uint64_t)total || want > (uint64_t)free_pages) {
          ow_kprintf("[FAIL] alloc %llu bytes (%llu page(s)): kernel pool "
                     "exhausted (%u of %u 4-KiB pages free)\r\n",
                     (unsigned long long)size, (unsigned long long)want,
                     free_pages, total);
          continue;
        }
        pages = (uint32_t)want;
        addr = OwMemAllocatePages(pages);
        if (addr == 0u) {
          ow_kprintf("[FAIL] alloc %llu bytes (%u page(s)): frame allocator "
                     "refused the request\r\n",
                     (unsigned long long)size, pages);
        } else {
          ow_kprintf("[OK] Allocated %u page(s) (%llu bytes) at 0x%llX; pool "
                     "%u/%u pages used\r\n",
                     pages, (unsigned long long)size,
                     (unsigned long long)addr, OwMemPagesUsed(),
                     OwMemPagesTotal());
        }
      } else if (ow_strcmp(cmd, "load") == 0) {
        char *path = ow_strtok((void *)0, " ");
        char *tier_str = ow_strtok((void *)0, " ");
        uint32_t tier;
        if (!path || !tier_str) {
          ow_kprintf("Usage: load <path> <tier>\r\n");
          continue;
        }
        tier = ow_atoi(tier_str);
        if (tier < 1 || tier > 3) {
          ow_kprintf("Error: Tier must be 1, 2, or 3.\r\n");
          continue;
        }
        if (ow_status_success(
                OwSentinelValidateDriver(path, (OW_DRIVER_TIER)tier))) {
          ow_kprintf("[OK] Driver '%s' loaded into Tier %u.\r\n", path, tier);
        } else {
          OwDiagBanHammer(OW_B_TIER_EXTENSION_VIOLATION, "fltrmgr",
                          "Unauthorized driver");
        }
      } else if (ow_strcmp(cmd, "write") == 0) {
        char *name = ow_strtok((void *)0, " ");
        char *text = shell_tail_after(name);
        OW_STATUS cs;
        if (!name || !text) {
          ow_kprintf("Usage: write <name> <text>\r\n");
          continue;
        }
        if (!OwSuperUnicodeScssNameSafe((const uint8_t *)name,
                                        ow_strlen(name))) {
          ow_kprintf("[ERROR] name refused by SCSS identifier policy\r\n");
          continue;
        }
        cs = OwVfsCreateFile(name, 0);
        if (ow_status_success(cs) || cs == OW_ERR_ALREADY_EXISTS) {
          if (ow_status_success(OwVfsWriteFile(name, (const uint8_t *)text,
                                               (uint32_t)ow_strlen(text)))) {
            ow_kprintf("[OK] Written to '%s'.\r\n", name);
          } else {
            ow_kprintf("[ERROR] Write failed.\r\n");
          }
        } else {
          ow_kprintf("[ERROR] Create failed (code 0x%X).\r\n",
                     (unsigned int)cs);
        }
      } else if (ow_strcmp(cmd, "read") == 0) {
        char *name = ow_strtok((void *)0, " ");
        uint8_t buf[1024];
        uint32_t n;
        if (!name) {
          ow_kprintf("Usage: read <name>\r\n");
          continue;
        }
        ow_memset(buf, 0, sizeof(buf));
        n = OwVfsReadFile(name, buf, sizeof(buf) - 1);
        if (n > 0) {
          ow_kprintf("[OK] Read %u bytes:\r\n", n);
          ow_kprintf("---\r\n%s\r\n---\r\n", (char *)buf);
        } else {
          ow_kprintf("[ERROR] Read failed (missing or empty file).\r\n");
        }
      } else if (ow_strcmp(cmd, "route") == 0) {
        char *addr_str = ow_strtok((void *)0, " ");
        uint64_t addr;
        uint32_t iface = 0;
        uint64_t next_hop = 0;
        if (!addr_str) {
          ow_kprintf("Usage: route <44bit_hex>\r\n");
          continue;
        }
        addr = ow_strtoull(addr_str, (void *)0, 16);
        if (ow_status_success(OwNetLookupRoute(addr, &iface, &next_hop))) {
          ow_kprintf("[ROUTE] Interface: %u, NextHop: 0x%llX\r\n", iface,
                     (unsigned long long)next_hop);
        } else {
          ow_kprintf("[ROUTE] No match for 0x%llX\r\n",
                     (unsigned long long)addr);
        }
      } else if (ow_strcmp(cmd, "sucs") == 0) {
        char *arg = ow_strtok((void *)0, " ");
        int mode;
        if (!arg || ow_strcmp(arg, "status") == 0) {
          ow_kprintf("[SUCS] active=%s pending=%s reboot=%u changes=%u\r\n",
                     OwSucsActiveMode() == 0
                         ? "BASE"
                         : (OwSucsActiveMode() == 1 ? "EXTENDED" : "?"),
                     OwSucsPendingMode() == 0
                         ? "BASE"
                         : (OwSucsPendingMode() == 1 ? "EXTENDED" : "?"),
                     OwSucsIsRebootRequired() ? 1 : 0, OwSucsModeChangeCount());
        } else if (ow_strcmp(arg, "base") == 0) {
          mode = OwSucsRequestModeSwitch(0);
          ow_kprintf("[SUCS] request: %s\r\n",
                     mode == 3 ? "staged, reboot required (or 'sucs commit')"
                               : mode == 2 ? "already active"
                                           : mode == 1 ? "invalid mode"
                                                       : "error");
        } else if (ow_strcmp(arg, "ext") == 0) {
          mode = OwSucsRequestModeSwitch(1);
          ow_kprintf("[SUCS] request: %s\r\n",
                     mode == 3 ? "staged, reboot required (or 'sucs commit')"
                               : mode == 2 ? "already active"
                                           : mode == 1 ? "invalid mode"
                                                       : "error");
        } else if (ow_strcmp(arg, "commit") == 0 ||
                   ow_strcmp(arg, "apply") == 0) {
          /* The mode-change library stages a switch and asks for a reboot,
           * because a deployed system applies it from persistent storage on
           * the next boot.  This live test volume is a RAM disk, so a reboot
           * would discard the request (and all other state) before it could be
           * committed.  Committing here applies the staged mode to the running
           * kernel, which is the only way to actually exercise EXTENDED. */
          if (OwSucsCommitNow()) {
            ow_kprintf("[SUCS] committed: active=%s pending=%s reboot=0 "
                       "changes=%u\r\n",
                       OwSucsActiveMode() == 1 ? "EXTENDED" : "BASE",
                       OwSucsPendingMode() == 1 ? "EXTENDED" : "BASE",
                       OwSucsModeChangeCount());
          } else {
            ow_kprintf("[SUCS] nothing to commit (active=%s pending=%s)\r\n",
                       OwSucsActiveMode() == 0 ? "BASE" : "EXTENDED",
                       OwSucsPendingMode() == 0 ? "BASE" : "EXTENDED");
          }
        } else {
          ow_kprintf("Usage: sucs [status|base|ext|commit]\r\n");
        }
      } else if (ow_strcmp(cmd, "oktp") == 0) {
        /* SUTR-014 OKTP: the machine-readable OpenWindows text integration
         * profile.  Reports the cumulative KT levels, the matrix/gap/gate
         * counts, and runs the citation/level verification gate. */
        const char *oktp_bad_doc = (const char *)0;
        size_t oktp_bad_index = 0u;
        oktp_status_t oktp_st = OwSuperUnicodeOkTpVerify(&oktp_bad_doc,
                                                         &oktp_bad_index);
        ow_kprintf("[OKTP] %s\r\n", OwSuperUnicodeOkTpVersion());
        ow_kprintf("[OKTP] KT-0(encoding)=%u KT-1(bounded)=%u "
                   "KT-2(console)=%u\r\n",
                   OwSuperUnicodeOkTpLevelMet(OKTP_LEVEL_KT0) ? 1u : 0u,
                   OwSuperUnicodeOkTpLevelMet(OKTP_LEVEL_KT1) ? 1u : 0u,
                   OwSuperUnicodeOkTpLevelMet(OKTP_LEVEL_KT2) ? 1u : 0u);
        ow_kprintf("[OKTP] matrix=%u gaps=%u gates=%u\r\n",
                   (unsigned)OwSuperUnicodeOkTpMatrixCount(),
                   (unsigned)OwSuperUnicodeOkTpGapCount(),
                   (unsigned)OwSuperUnicodeOkTpGateCount());
        ow_kprintf("[STRATA] ready=%u head=0x%llX scp=%llu bancode_dropped=%llu bold=%u SUSICL=%s\r\n",
                   OwSuperUnicodeStrataReady() ? 1u : 0u,
                   (unsigned long long)OwSuperUnicodeStrataHeadRev(),
                   (unsigned long long)OwSuperUnicodeScpDirectiveCount(),
                   (unsigned long long)OwSuperUnicodeScpBancodeDropped(),
                   OwSuperUnicodeScpBoldActive() ? 1u : 0u,
                   OwSuperUnicodeStdicVersion());
        if (oktp_st == OKTP_OK) {
          ow_kprintf("[OKTP] verify=OK (citation/level gate passed)\r\n");
        } else {
          ow_kprintf("[OKTP] verify=FAILED %s doc=%s index=%u\r\n",
                     OwSuperUnicodeOkTpStatusName(oktp_st),
                     oktp_bad_doc ? oktp_bad_doc : "(structural)",
                     (unsigned)oktp_bad_index);
        }
      } else if (ow_strcmp(cmd, "locale") == 0) {
        char *arg = ow_strtok((void *)0, " ");
        if (!arg) {
          ow_kprintf("[LOCALE] %s (SUSICl/SLDF)\r\n",
                     OwSuperUnicodeGetLocale());
        } else if (OwSuperUnicodeSetLocale(arg)) {
          ow_kprintf("[LOCALE] set %s\r\n", OwSuperUnicodeGetLocale());
        } else {
          ow_kprintf("[LOCALE] unavailable tag '%s'\r\n", arg);
        }
      } else if (ow_strcmp(cmd, "strata") == 0) {
        char *sub = ow_strtok((void *)0, " ");
        if (!sub || ow_strcmp(sub, "status") == 0) {
          uint64_t main_head = 0u;
          (void)OwSuperUnicodeStrataBranchHead("main", &main_head);
          ow_kprintf("[STRATA] ready=%u sucd=%u head=0x%llX revs=%u "
                     "main=0x%llX\r\n",
                     OwSuperUnicodeStrataReady() ? 1u : 0u,
                     OwSuperUnicodeSucdReady() ? 1u : 0u,
                     (unsigned long long)OwSuperUnicodeStrataHeadRev(),
                     (unsigned)OwSuperUnicodeStrataRevisionCount(),
                     (unsigned long long)main_head);
        } else if (ow_strcmp(sub, "branch") == 0) {
          char *name = ow_strtok((void *)0, " ");
          if (!name) {
            ow_kprintf("Usage: strata branch <name>\r\n");
          } else {
            ow_kprintf("[STRATA] branch '%s': %s\r\n", name,
                       OwSuperUnicodeStrataBranchCreate(name) ? "created"
                                                              : "FAILED");
          }
        } else if (ow_strcmp(sub, "checkout") == 0) {
          char *what = ow_strtok((void *)0, " ");
          if (!what) {
            ow_kprintf("Usage: strata checkout <branch|rev-hex>\r\n");
          } else if (OwSuperUnicodeStrataCheckoutBranch(what)) {
            ow_kprintf("[STRATA] checked out branch '%s'\r\n", what);
          } else if (OwSuperUnicodeStrataCheckoutRev(
                         (uint64_t)ow_strtoull(what, (void *)0, 16))) {
            ow_kprintf("[STRATA] checked out rev 0x%llX\r\n",
                       (unsigned long long)OwSuperUnicodeStrataHeadRev());
          } else {
            ow_kprintf("[STRATA] checkout FAILED for '%s'\r\n", what);
          }
        } else if (ow_strcmp(sub, "allocate") == 0) {
          char *cp_s = ow_strtok((void *)0, " ");
          char *name = ow_strtok((void *)0, " ");
          if (!cp_s) {
            ow_kprintf("Usage: strata allocate <cp-hex> <name>\r\n");
          } else {
            uint32_t cp = (uint32_t)ow_strtoull(cp_s, (void *)0, 16);
            ow_kprintf("[STRATA] allocate U+%X '%s': %s\r\n", cp,
                       name ? name : "",
                       OwSuperUnicodeStrataAllocate(cp, name) ? "committed"
                                                              : "FAILED");
          }
        } else if (ow_strcmp(sub, "relocate") == 0) {
          char *src_s = ow_strtok((void *)0, " ");
          char *dst_s = ow_strtok((void *)0, " ");
          if (!src_s || !dst_s) {
            ow_kprintf("Usage: strata relocate <src-hex> <dst-hex>\r\n");
          } else {
            ow_kprintf("[STRATA] relocate U+%llX -> U+%llX: %s\r\n",
                       (unsigned long long)ow_strtoull(src_s, (void *)0, 16),
                       (unsigned long long)ow_strtoull(dst_s, (void *)0, 16),
                       OwSuperUnicodeStrataRelocate(
                           (uint32_t)ow_strtoull(src_s, (void *)0, 16),
                           (uint32_t)ow_strtoull(dst_s, (void *)0, 16))
                           ? "committed"
                           : "FAILED");
          }
        } else if (ow_strcmp(sub, "merge") == 0) {
          char *name = ow_strtok((void *)0, " ");
          uint32_t conflicts = 0u;
          if (!name) {
            ow_kprintf("Usage: strata merge <branch>\r\n");
          } else if (OwSuperUnicodeStrataMerge(name, &conflicts)) {
            ow_kprintf("[STRATA] merged '%s' (head=0x%llX)\r\n", name,
                       (unsigned long long)OwSuperUnicodeStrataHeadRev());
          } else if (conflicts != 0u) {
            ow_kprintf("[STRATA] merge '%s' CONFLICT (%u conflict(s))\r\n",
                       name, conflicts);
          } else {
            ow_kprintf("[STRATA] merge FAILED for '%s'\r\n", name);
          }
        } else if (ow_strcmp(sub, "save") == 0) {
          ow_kprintf("[STRATA] persist: %s\r\n",
                     OwSuperUnicodeStrataPersist() ? "saved" : "FAILED");
        } else {
          ow_kprintf("Usage: strata "
                     "[status|branch <name>|checkout <branch|rev>|"
                     "allocate <cp> <name>|relocate <src> <dst>|"
                     "merge <branch>|save]\r\n");
        }
      } else if (ow_strcmp(cmd, "char") == 0) {
        char *name = ow_strtok((void *)0, " ");
        uint8_t bytes[64];
        size_t blen = 0u;
        if (!name) {
          ow_kprintf("Usage: char <NAMED-SEQUENCE>\r\n");
        } else if (OwSuperUnicodeResolveNamedSequence(name, bytes,
                                                      sizeof(bytes), &blen)) {
          uint32_t cp = 0u;
          size_t i;
          ow_kprintf("[CHAR] %s ->", name);
          OwSuperUnicodeDecodeReset();
          for (i = 0u; i < blen; i++) {
            if (OwSuperUnicodeDecodeByte(bytes[i], &cp)) {
              ow_kprintf(" U+%04X", cp);
            }
          }
          ow_kprintf("  echo: ");
          shell_echo_bytes(bytes, blen);
          ow_kprintf("\r\n");
          /* Per-codepoint property report (SSP/SIP/SUKEMET/SUEAS/SUEPS
           * through the façade): script, width, SUVMP state/name, and
           * whichever specialized property registers the codepoint. */
          OwSuperUnicodeDecodeReset();
          for (i = 0u; i < blen; i++) {
            if (OwSuperUnicodeDecodeByte(bytes[i], &cp)) {
              uint32_t eff = 0u;
              uint32_t width = 0u;
              uint32_t state = 0u;
              char cname[96];
              size_t nlen = 0u;
              uint16_t radical = 0u;
              uint8_t strokes = 0u;
              uint8_t gardiner = 0u;
              uint8_t core = 0u;
              uint32_t hflags = 0u;
              uint32_t pflags = 0u;
              ow_kprintf("[CHAR]   U+%04X script=%u", cp,
                         OwSuperUnicodeCpScript(cp));
              if (OwSuperUnicodeCpTextInfo(cp, &eff, &width, &state, cname,
                                           sizeof(cname), &nlen)) {
                ow_kprintf(" w=%u state=%u units=%u name=\"%s\"", width,
                           state, OwSuperUnicodeCpColumnUnits(cp),
                           nlen > 0u ? cname : "?");
              }
              if (OwSuperUnicodeCpIdeographicProps(cp, &radical, &strokes,
                                                   (uint32_t *)0)) {
                ow_kprintf(" ideo(rad=%u,str=%u)", radical, strokes);
              }
              if (OwSuperUnicodeCpHieroglyphInfo(cp, &gardiner, &core,
                                                 &hflags)) {
                ow_kprintf(" hiero(gard=%u,core=%u,kind=0x%X)", gardiner,
                           core, hflags);
              }
              if (OwSuperUnicodeCpPresentation(cp, &pflags) &&
                  (pflags & OW_SU_PRES_EMOJI) != 0u) {
                ow_kprintf(" pres=0x%X", pflags);
              }
              ow_kprintf("\r\n");
            }
          }
        } else {
          ow_kprintf("[CHAR] unknown named sequence '%s'\r\n", name);
        }
      } else if (ow_strcmp(cmd, "regex") == 0) {
        char *pattern = ow_strtok((void *)0, " ");
        char *text = pattern ? shell_tail_after(pattern) : (char *)0;
        bool matched = false;
        if (!pattern || !text) {
          ow_kprintf("Usage: regex <pattern> <text>\r\n");
        } else if (OwSuperUnicodeRegexTest((const uint8_t *)pattern,
                                           ow_strlen(pattern),
                                           (const uint8_t *)text,
                                           ow_strlen(text), &matched)) {
          ow_kprintf("[REGEX] %s\r\n", matched ? "MATCH" : "no match");
        } else {
          ow_kprintf("[REGEX] invalid pattern or text\r\n");
        }
      } else if (ow_strcmp(cmd, "find") == 0) {
        char *pattern = ow_strtok((void *)0, " ");
        uint32_t count = 0;
        OW_STATUS fst;
        if (!pattern) {
          ow_kprintf("Usage: find <regex-pattern>\r\n");
          continue;
        }
        fst = OwFsOwfsListFiltered(g_CwdInode, (const uint8_t *)pattern,
                                   (uint32_t)ow_strlen(pattern), &count);
        if (ow_status_success(fst)) {
          ow_kprintf("[FIND] %s: %u entr%s\r\n", g_CwdPath, count,
                     count == 1u ? "y" : "ies");
        } else {
          ow_kprintf("[FIND] FAILED (code 0x%X)\r\n", (unsigned int)fst);
        }
      } else if (ow_strcmp(cmd, "date") == 0) {
        /* SUSCIL/SLDF date formatting of the uptime clock (epoch
         * 2026-01-01 + uptime days; civil-from-days conversion). */
        uint64_t ms = OwHalUptimeMs();
        uint64_t days = ms / 86400000ull;
        uint64_t rem = ms % 86400000ull;
        ow_su_datetime_t dt;
        uint8_t bytes[160];
        size_t produced = 0u;
        /* Add the uptime days onto the 2026-01-01 epoch date. */
        {
          int64_t yy = 2026;
          uint32_t mm = 1u;
          uint32_t dd = 1u;
          uint64_t left = days;
          for (;;) {
            static const uint8_t mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
            uint32_t dim = mdays[mm - 1u];
            if (mm == 2u &&
                ((yy % 4 == 0 && yy % 100 != 0) || yy % 400 == 0)) {
              dim = 29u;
            }
            if (left < dim) {
              dd = 1u + (uint32_t)left;
              break;
            }
            left -= dim;
            mm++;
            if (mm > 12u) {
              mm = 1u;
              yy++;
            }
          }
          dt.year = (int32_t)yy;
          dt.month = (uint8_t)mm;
          dt.day = (uint8_t)dd;
        }
        dt.hour = (uint8_t)(rem / 3600000ull);
        dt.minute = (uint8_t)((rem % 3600000ull) / 60000ull);
        dt.second = (uint8_t)((rem % 60000ull) / 1000ull);
        dt.nanosecond = 0u;
        dt.tz_offset_minutes = 0;
        ow_kprintf("[DATE] uptime %llu ms\r\n", (unsigned long long)ms);
        if (OwSuperUnicodeFormatDateTime(&dt, OW_SU_DATETIME_BOTH,
                                         OW_SU_STYLE_MEDIUM, bytes,
                                         sizeof(bytes), &produced)) {
          ow_kprintf("[DATE] ");
          shell_echo_bytes(bytes, produced);
          ow_kprintf("\r\n");
        } else {
          ow_kprintf("[DATE] SUSCIL formatting unavailable\r\n");
        }
      } else if (ow_strcmp(cmd, "money") == 0) {
        char *amount = ow_strtok((void *)0, " ");
        char *code = ow_strtok((void *)0, " ");
        uint8_t bytes[160];
        size_t produced = 0u;
        if (!amount) {
          ow_kprintf("Usage: money <amount> [currency-code]\r\n");
        } else if (OwSuperUnicodeFormatCurrency(amount, code ? code : "USD",
                                                bytes, sizeof(bytes),
                                                &produced)) {
          ow_kprintf("[MONEY] ");
          shell_echo_bytes(bytes, produced);
          ow_kprintf("\r\n");
        } else {
          ow_kprintf("[MONEY] formatting FAILED for '%s'\r\n", amount);
        }
      } else if (ow_strcmp(cmd, "fold") == 0) {
        char *text = shell_tail_after(cmd);
        uint8_t bytes[640];
        size_t produced = 0u;
        if (!text || !text[0]) {
          ow_kprintf("Usage: fold <text>\r\n");
        } else if (OwSuperUnicodeTransliterateFold((const uint8_t *)text,
                                                   ow_strlen(text), false,
                                                   bytes, sizeof(bytes),
                                                   &produced)) {
          ow_kprintf("[FOLD] ");
          shell_echo_bytes(bytes, produced);
          ow_kprintf("\r\n");
        } else {
          ow_kprintf("[FOLD] FAILED (malformed SUTF or too long)\r\n");
        }
      } else if (ow_strcmp(cmd, "hostname") == 0) {
        char *name = ow_strtok((void *)0, " ");
        if (!name) {
          ow_kprintf("[HOST] %s\r\n", OwNetGetHostname());
        } else if (!OwSuperUnicodeValidDomainLabel((const uint8_t *)name,
                                                   ow_strlen(name))) {
          ow_kprintf("[HOST] '%s' is not a valid SIDN label\r\n", name);
        } else if (ow_status_success(OwNetSetHostname(name))) {
          ow_kprintf("[HOST] set %s\r\n", OwNetGetHostname());
        } else {
          ow_kprintf("[HOST] FAILED\r\n");
        }
      } else if (ow_strcmp(cmd, "link") == 0) {
        char *text = shell_tail_after(cmd);
        ow_su_link_span_t spans[16];
        size_t found = 0u;
        uint32_t cps[256];
        size_t cp_count = 0u;
        size_t blen = 0u;
        size_t i;
        if (!text || !text[0]) {
          ow_kprintf("Usage: link <text>\r\n");
          continue;
        }
        blen = ow_strlen(text);
        OwSuperUnicodeDecodeReset();
        for (i = 0u; i < blen && cp_count < 256u; i++) {
          uint32_t cp = 0u;
          if (OwSuperUnicodeDecodeByte((uint8_t)text[i], &cp)) {
            cps[cp_count++] = cp;
          }
        }
        found = OwSuperUnicodeScanLinks((const uint8_t *)text, blen, spans,
                                        16u);
        ow_kprintf("[LINK] %u link(s)\r\n", (unsigned)found);
        for (i = 0u; i < found; i++) {
          uint32_t j;
          ow_kprintf("[LINK] kind=%u [%u,%u): ", spans[i].kind,
                     spans[i].start_cp, spans[i].end_cp);
          for (j = spans[i].start_cp; j < spans[i].end_cp && j < 256u; j++) {
            uint8_t enc[6];
            size_t enc_len = 0u;
            if (OwSuperUnicodeEncodeCp(cps[j], enc, sizeof(enc), &enc_len)) {
              shell_echo_bytes(enc, enc_len);
            }
          }
          ow_kprintf("\r\n");
        }
      } else if (ow_strcmp(cmd, "vip") == 0) {
        char *sub = ow_strtok((void *)0, " ");
        uint32_t code;
        if (!sub) {
          ow_kprintf("Usage: vip <mount|resolve|index|lookup|verify>\r\n");
          continue;
        }
        if (ow_strcmp(sub, "mount") == 0) {
          char *v = ow_strtok((void *)0, " ");
          char *s = ow_strtok((void *)0, " ");
          char *l = ow_strtok((void *)0, " ");
          if (!v || !s || !l) {
            ow_kprintf("Usage: vip mount <vol> <sector> <label>\r\n");
            continue;
          }
          code = OwVipRegisterVolume((uint32_t)ow_strtoull(v, (void *)0, 10),
                                     ow_strtoull(s, (void *)0, 10), l);
          ow_kprintf("[VIP] mount code 0x%X\r\n", code);
        } else if (ow_strcmp(sub, "resolve") == 0) {
          char *v = ow_strtok((void *)0, " ");
          uint64_t base = 0;
          if (!v) {
            ow_kprintf("Usage: vip resolve <vol>\r\n");
            continue;
          }
          code = OwVipResolveVolume((uint32_t)ow_strtoull(v, (void *)0, 10),
                                    &base);
          if (OwVipIsSuccessCode(code)) {
            ow_kprintf("[VIP] volume %u base LBA %llu\r\n",
                       (unsigned int)ow_strtoull(v, (void *)0, 10),
                       (unsigned long long)base);
          } else {
            ow_kprintf("[VIP] resolve failed code 0x%X\r\n", code);
          }
        } else if (ow_strcmp(sub, "index") == 0) {
          char *p = ow_strtok((void *)0, " ");
          char *so = ow_strtok((void *)0, " ");
          char *fl = ow_strtok((void *)0, " ");
          if (!p || !so || !fl) {
            ow_kprintf("Usage: vip index <path> <sector> <flags>\r\n");
            continue;
          }
          code = OwVipIndexInsert(p, ow_strtoull(so, (void *)0, 10),
                                  (uint32_t)ow_strtoull(fl, (void *)0, 16));
          ow_kprintf("[VIP] index code 0x%X (entries=%d)\r\n", code,
                     OwVipIndexEntryCount());
        } else if (ow_strcmp(sub, "lookup") == 0) {
          char *p = ow_strtok((void *)0, " ");
          uint64_t so = 0;
          uint32_t fl = 0;
          if (!p) {
            ow_kprintf("Usage: vip lookup <path>\r\n");
            continue;
          }
          code = OwVipIndexLookup(p, &so, &fl);
          if (OwVipIsSuccessCode(code)) {
            ow_kprintf("[VIP] '%s' sector_offset=%llu flags=0x%X\r\n", p,
                       (unsigned long long)so, fl);
          } else {
            ow_kprintf("[VIP] lookup miss code 0x%X\r\n", code);
          }
        } else if (ow_strcmp(sub, "verify") == 0) {
          code = OwVipVerifyIndex();
          ow_kprintf("[VIP] integrity code 0x%X (entries=%d)\r\n", code,
                     OwVipIndexEntryCount());
        } else {
          ow_kprintf("Unknown vip subcommand.\r\n");
        }
      } else if (ow_strcmp(cmd, "fs") == 0) {
        char *sub = ow_strtok((void *)0, " ");
        OW_STATUS st;
        if (!sub) {
          ow_kprintf(
              "Usage: fs "
              "<format|mount|umount|mkdir|create|write|read|list|status>\r\n");
          continue;
        }
        if (ow_strcmp(sub, "format") == 0) {
          char *label = ow_strtok((void *)0, " ");
          if (!label)
            label = (char *)"OWINIT";
          st = OwFsOwfsFormat((const uint8_t *)label,
                              (uint32_t)ow_strlen(label));
          ow_kprintf("[FS] format: %s (code 0x%X)\r\n",
                     ow_status_success(st) ? "OK" : "FAILED", (unsigned int)st);
        } else if (ow_strcmp(sub, "mount") == 0) {
          st = OwFsOwfsMount();
          ow_kprintf("[FS] owfs mount: %s (code 0x%X)\r\n",
                     ow_status_success(st) ? "OK" : "FAILED", (unsigned int)st);
        } else if (ow_strcmp(sub, "umount") == 0) {
          st = OwFsOwfsUnmount();
          ow_kprintf("[FS] owfs umount: %s (code 0x%X)\r\n",
                     ow_status_success(st) ? "OK" : "FAILED", (unsigned int)st);
        } else if (ow_strcmp(sub, "mkdir") == 0) {
          char *n = ow_strtok((void *)0, " ");
          uint32_t ino = 0;
          if (!n) {
            ow_kprintf("Usage: fs mkdir <name>\r\n");
            continue;
          }
          st = OwFsOwfsMkdir(n, &ino);
          ow_kprintf("[FS] mkdir '%s': %s (ino %u, code 0x%X)\r\n", n,
                     ow_status_success(st) ? "OK" : "FAILED", ino,
                     (unsigned int)st);
        } else if (ow_strcmp(sub, "create") == 0) {
          char *n = ow_strtok((void *)0, " ");
          uint32_t ino = 0;
          if (!n) {
            ow_kprintf("Usage: fs create <name>\r\n");
            continue;
          }
          st = OwFsOwfsCreate(n, &ino);
          ow_kprintf("[FS] create '%s': %s (ino %u, code 0x%X)\r\n", n,
                     ow_status_success(st) ? "OK" : "FAILED", ino,
                     (unsigned int)st);
        } else if (ow_strcmp(sub, "write") == 0) {
          char *n = ow_strtok((void *)0, " ");
          char *t = shell_tail_after(n);
          if (!n || !t) {
            ow_kprintf("Usage: fs write <name> <text>\r\n");
            continue;
          }
          st = OwFsOwfsWrite(n, (const uint8_t *)t, (uint32_t)ow_strlen(t));
          ow_kprintf("[FS] write '%s': %s (code 0x%X)\r\n", n,
                     ow_status_success(st) ? "OK" : "FAILED", (unsigned int)st);
        } else if (ow_strcmp(sub, "read") == 0) {
          char *n = ow_strtok((void *)0, " ");
          uint8_t buf[512];
          uint32_t got = 0;
          if (!n) {
            ow_kprintf("Usage: fs read <name>\r\n");
            continue;
          }
          ow_memset(buf, 0, sizeof(buf));
          st = OwFsOwfsRead(n, buf, sizeof(buf) - 1, &got);
          if (ow_status_success(st)) {
            ow_kprintf("[FS] read '%s' (%u bytes):\r\n---\r\n%s\r\n---\r\n", n,
                       got, (char *)buf);
          } else {
            ow_kprintf("[FS] read '%s': FAILED (code 0x%X)\r\n", n,
                       (unsigned int)st);
          }
        } else if (ow_strcmp(sub, "list") == 0) {
          uint32_t count = 0;
          st = OwFsOwfsList(&count);
          ow_kprintf("[FS] list root: %s (%u entries)\r\n",
                     ow_status_success(st) ? "OK" : "FAILED", count);
        } else if (ow_strcmp(sub, "status") == 0) {
          ow_kprintf("[FS] OWFS: %s  free blocks: %u\r\n",
                     OwDiskOwfsMounted() ? "MOUNTED" : "DETACHED",
                     (unsigned int)OwFsOwfsFreeBlocks());
          ow_kprintf("[FS] USFS: %s  free blocks: %u\r\n",
                     OwDiskUsfsMounted() ? "MOUNTED" : "DETACHED",
                     (unsigned int)OwFsUsfsFreeBlocks());
        } else {
          ow_kprintf("Unknown fs subcommand.\r\n");
        }
      } else if (ow_strcmp(cmd, "trap") == 0) {
        char *type = ow_strtok((void *)0, " ");
        if (!type) {
          ow_kprintf("Usage: trap <div0|gp|pf|ud|ss|df|bp>\r\n");
          ow_kprintf("  div0 - #DE (Vector 0: Divide Error)\r\n");
          ow_kprintf("  bp   - #BP (Vector 3: Breakpoint)\r\n");
          ow_kprintf("  ud   - #UD (Vector 6: Invalid Opcode)\r\n");
          ow_kprintf("  df   - #DF (Vector 8: Double Fault)\r\n");
          ow_kprintf("  ss   - #SS (Vector 12: Stack-Segment Fault)\r\n");
          ow_kprintf("  gp   - #GP (Vector 13: General Protection Fault)\r\n");
          ow_kprintf("  pf   - #PF (Vector 14: Page Fault)\r\n");
          continue;
        }
        if (ow_strcmp(type, "div0") == 0 || ow_strcmp(type, "de") == 0) {
          execute_trap("Divide Error", 0x00000000U,
                       "Divide by zero fault (#DE)");
        } else if (ow_strcmp(type, "gp") == 0 || ow_strcmp(type, "gpf") == 0) {
          execute_trap("General Protection", 0x0000000DU,
                       "General protection fault (#GP)");
        } else if (ow_strcmp(type, "pf") == 0 ||
                   ow_strcmp(type, "pagefault") == 0) {
          execute_trap("Page Fault", 0x0000000EU,
                       "Unmapped page translation fault (#PF)");
        } else if (ow_strcmp(type, "ud") == 0 || ow_strcmp(type, "ud2") == 0 ||
                   ow_strcmp(type, "invalid") == 0) {
          execute_trap("Invalid Opcode", 0x00000006U,
                       "Undefined instruction (#UD / ud2)");
        } else if (ow_strcmp(type, "ss") == 0 ||
                   ow_strcmp(type, "stack") == 0) {
          execute_trap("Stack-Segment Fault", 0x0000000CU,
                       "Stack-segment or alignment violation (#SS)");
        } else if (ow_strcmp(type, "df") == 0 ||
                   ow_strcmp(type, "doublefault") == 0) {
          execute_trap("Double Fault", 0x00000008U,
                       "Double fault exception (#DF)");
        } else if (ow_strcmp(type, "bp") == 0 || ow_strcmp(type, "int3") == 0) {
          execute_trap("Breakpoint", 0x00000003U,
                       "Breakpoint trap (#BP / int3)");
        } else if (ow_strcmp(type, "of") == 0 || ow_strcmp(type, "into") == 0) {
          execute_trap("Overflow", 0x00000004U, "Overflow trap (#OF / into)");
        } else {
          ow_kprintf(
              "Unknown trap type '%s'. Type 'trap' for available vectors.\r\n",
              type);
        }
      } else if (ow_strcmp(cmd, "nuke") == 0) {
        char *code_str = ow_strtok((void *)0, " ");
        uint32_t code;
        if (!code_str) {
          ow_kprintf("Usage: nuke <bancode_hex>\r\n");
          continue;
        }
        code = (uint32_t)ow_strtoull(code_str, (void *)0, 16);
        OwDiagBanHammer(code, "shell", "Manual nuke");
      } else if (ow_strcmp(cmd, "shutdown") == 0 ||
                 ow_strcmp(cmd, "poweroff") == 0 ||
                 ow_strcmp(cmd, "power") == 0) {
        ow_kprintf("[SHUTDOWN] poweroff requested\r\n");
        OwRcShutdown();
        OwAcpiPowerOff();
      } else if (ow_strcmp(cmd, "reboot") == 0 ||
                 ow_strcmp(cmd, "reset") == 0) {
        ow_kprintf("[SHUTDOWN] restart requested\r\n");
        OwRcRestart();
        OwAcpiReset();
      } else if (ow_strcmp(cmd, "acpi") == 0) {
        OwAcpiStatus();
      } else if (ow_strcmp(cmd, "safeoff") == 0) {
        /* Secret command: not listed in help. The switch is only
         * usable through the Ring 3 system-call gateway; the kernel
         * never arms the soft power-off screen on its own. */
        char *state = ow_strtok((void *)0, " ");
        bool enable;
        if (!state) {
          ow_kprintf("Usage: safeoff <on|off>\r\n");
          continue;
        }
        enable = (ow_strcmp(state, "on") == 0);
        if (ow_status_success(OwApiSetSafePowerOffScreen(enable))) {
          ow_kprintf("[ACPI] safe power-off screen: %s\r\n",
                     enable ? "armed" : "disarmed");
        } else {
          ow_kprintf(
              "[ACPI] gateway rejected safe power-off screen request\r\n");
        }
      } else if (ow_strcmp(cmd, "autoreboot") == 0) {
        /* Usermode-only crash screen autoreboot control. */
        char *state = ow_strtok((void *)0, " ");
        bool enable;
        if (!state) {
          ow_kprintf("Usage: autoreboot <on|off>\r\n");
          continue;
        }
        enable = (ow_strcmp(state, "on") == 0 || ow_strcmp(state, "1") == 0 ||
                  ow_strcmp(state, "enable") == 0 || ow_strcmp(state, "true") == 0);
        if (ow_status_success(OwApiSetAutoReboot(enable))) {
          ow_kprintf("[CRASH] autoreboot: %s\r\n", enable ? "enabled" : "disabled");
        } else {
          ow_kprintf("[CRASH] gateway rejected autoreboot request\r\n");
        }
      } else if (ow_strcmp(cmd, "kdump") == 0) {
        /* Usermode-only crash screen kdump control. */
        char *state = ow_strtok((void *)0, " ");
        bool enable;
        if (!state) {
          ow_kprintf("Usage: kdump <on|off>\r\n");
          continue;
        }
        enable = (ow_strcmp(state, "on") == 0 || ow_strcmp(state, "1") == 0 ||
                  ow_strcmp(state, "enable") == 0 || ow_strcmp(state, "true") == 0);
        if (ow_status_success(OwApiSetKdump(enable))) {
          ow_kprintf("[CRASH] kdump: %s\r\n", enable ? "enabled" : "disabled");
        } else {
          ow_kprintf("[CRASH] gateway rejected kdump request\r\n");
        }
      } else {
        ow_kprintf("Unknown command. Type 'help'.\r\n");
      }
    }
  }
  return OW_SUCCESS;
}
