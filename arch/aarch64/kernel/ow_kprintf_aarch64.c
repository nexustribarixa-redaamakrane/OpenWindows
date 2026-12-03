/* ow_kprintf_aarch64.c - minimal kernel printf for the AArch64 ("Arch64") slice.
 *
 * The x86-64 build shares lib/kprintf.c, but that pulls in the SuperUnicode
 * console path.  This minimal slice implements the ow_kprintf family
 * (inc/ow_kprintf.h) directly over the PL011 UART with a small formatter:
 *   %s %c %d %i %u %x %X %p %%   (no width/precision - kept honestly minimal)
 * shared architecture-neutral callers (e.g. irql/ow_irql.c) only need the
 * symbol to exist.  Nothing here fabricates output.
 */
#include <stdint.h>
#include <stdarg.h>
#include <stddef.h>

#include "ow_kprintf.h"

void ow_uart_putc(char c);

static char *num_to_str(char *end, uint64_t v, unsigned base, int upper) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    *--end = '\0';
    if (v == 0) { *--end = '0'; return end; }
    while (v != 0) { *--end = digits[v % base]; v /= base; }
    return end;
}

typedef struct { int to_uart; char *out; uint32_t outsz; uint32_t pos; int count; } OUTCTX;

static void out_char(OUTCTX *c, char ch) {
    if (c->to_uart) ow_uart_putc(ch);
    else if (c->outsz != 0u && c->pos + 1u < c->outsz) c->out[c->pos] = ch;
    c->pos++; c->count++;
}

static void out_str(OUTCTX *c, const char *s) {
    if (s == (const char *)0) s = "(null)";
    while (*s) out_char(c, *s++);
}

static void out_num(OUTCTX *c, uint64_t v, unsigned base, int upper, int neg) {
    char buf[34]; char *s;
    if (neg) out_char(c, '-');
    s = num_to_str(buf + sizeof(buf), v, base, upper);
    out_str(c, s);
}

static int vformat(const char *fmt, va_list ap, OUTCTX *c) {
    for (; *fmt; fmt++) {
        if (*fmt != '%') { out_char(c, *fmt); continue; }
        fmt++;
        switch (*fmt) {
        case 0:   fmt--; break;
        case '%': out_char(c, '%'); break;
        case 'c': out_char(c, (char)va_arg(ap, int)); break;
        case 's': out_str(c, va_arg(ap, const char *)); break;
        case 'd': case 'i': {
            int v = va_arg(ap, int);
            if (v < 0) out_num(c, (uint64_t)(-(int64_t)v), 10u, 0, 1);
            else out_num(c, (uint64_t)v, 10u, 0, 0);
            break;
        }
        case 'u': out_num(c, va_arg(ap, unsigned), 10u, 0, 0); break;
        case 'x': out_num(c, va_arg(ap, unsigned), 16u, 0, 0); break;
        case 'X': out_num(c, va_arg(ap, unsigned), 16u, 1, 0); break;
        case 'p': out_str(c, "0x"); out_num(c, (uint64_t)(uintptr_t)va_arg(ap, void *), 16u, 0, 0); break;
        default:  out_char(c, '%'); out_char(c, *fmt); break;
        }
    }
    return c->count;
}

int ow_kprintf(const char *fmt, ...) {
    va_list ap; OUTCTX c; int r;
    c.to_uart = 1; c.out = (char *)0; c.outsz = 0u; c.pos = 0u; c.count = 0;
    va_start(ap, fmt);
    r = vformat(fmt, ap, &c);
    va_end(ap);
    return r;
}

int ow_vsnprintf(char *buf, uint32_t size, const char *fmt, va_list ap) {
    OUTCTX c; int r;
    c.to_uart = 0; c.out = buf; c.outsz = size; c.pos = 0u; c.count = 0;
    r = vformat(fmt, ap, &c);
    if (size != 0u) {
        uint32_t term = (c.pos < size) ? c.pos : (size - 1u);
        buf[term] = '\0';
    }
    return r;
}

int ow_ksnprintf(char *buf, uint32_t size, const char *fmt, ...) {
    va_list ap; int r;
    va_start(ap, fmt);
    r = ow_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return r;
}
