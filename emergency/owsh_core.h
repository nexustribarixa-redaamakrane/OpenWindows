/* owsh_core.h - shared native shell core for OWSH/OWRS (freestanding C). */
#ifndef OWSH_CORE_H
#define OWSH_CORE_H

#include "ow_gate.h"

#ifndef OWSH_LINE_MAX
#define OWSH_LINE_MAX 96
#endif
#ifndef OWSH_ARGS_MAX
#define OWSH_ARGS_MAX 8
#endif

typedef struct {
    const char *Name;
    const char *Verb;
    const char *Noun;
    const char *Help;
    int Restricted; /* 1 = available in OWRS */
} OWSH_CMD;

typedef struct {
    int   Argc;
    char *Argv[OWSH_ARGS_MAX];
    char  Buf[OWSH_LINE_MAX];
} OWSH_LINE;

static void owsh_puts(const char *s) { ow_gate_puts(s); }
static void owsh_putc(char c) { ow_gate_putc(c); }

static void owsh_put_u64(uint64_t v) {
    char d[20]; int n = 0;
    if (v == 0) { owsh_putc('0'); return; }
    while (v && n < (int)sizeof(d)) { d[n++] = (char)('0' + (int)(v % 10u)); v /= 10u; }
    while (n--) owsh_putc(d[n]);
}

static int owsh_char_eq(char a, char b) {
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
    return a == b;
}

static int owsh_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) { if (!owsh_char_eq(*a++, *b++)) return 0; }
    return *a == *b;
}

static int owsh_starts(const char *s, const char *p) {
    while (*p) { if (!*s || !owsh_char_eq(*s++, *p++)) return 0; }
    return 1;
}

static void owsh_trim(char *s) {
    char *p = s, *q;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) {
        q = s;
        while (*p) *q++ = *p++;
        *q = 0;
    }
    q = s;
    while (*q) q++;
    while (q > s && (q[-1] == ' ' || q[-1] == '\t' || q[-1] == '\r' || q[-1] == '\n')) { q[-1] = 0; q--; }
}

static int owsh_parse_line(OWSH_LINE *ln, const char *text) {
    int i = 0, j = 0;
    char c;
    if (!ln || !text) return 0;
    ln->Argc = 0;
    while (text[i] && j < OWSH_LINE_MAX - 1) { ln->Buf[j++] = text[i++]; }
    ln->Buf[j] = 0;
    owsh_trim(ln->Buf);
    i = 0;
    while (ln->Buf[i]) {
        while (ln->Buf[i] == ' ' || ln->Buf[i] == '\t') i++;
        if (!ln->Buf[i]) break;
        if (ln->Argc >= OWSH_ARGS_MAX) break;
        ln->Argv[ln->Argc++] = &ln->Buf[i];
        while (ln->Buf[i] && ln->Buf[i] != ' ' && ln->Buf[i] != '\t') i++;
        c = ln->Buf[i];
        if (!c) break;
        ln->Buf[i++] = 0;
    }
    return ln->Argc;
}

static const char *owsh_get_named(OWSH_LINE *ln, const char *name) {
    int i;
    if (!ln || !name) return (const char*)0;
    for (i = 1; i < ln->Argc; i++) {
        const char *a = ln->Argv[i];
        if ((a[0] == '-' || a[0] == '/') && owsh_streq(a + 1, name)) {
            if (i + 1 < ln->Argc) return ln->Argv[i + 1];
            return "";
        }
    }
    return (const char*)0;
}

static const char *owsh_first_positional(OWSH_LINE *ln) {
    int i;
    for (i = 1; i < ln->Argc; i++) {
        if (ln->Argv[i][0] != '-' && ln->Argv[i][0] != '/') return ln->Argv[i];
        /* skip named arg value */
        if (i + 1 < ln->Argc) i++;
    }
    return (const char*)0;
}

#endif /* OWSH_CORE_H */
