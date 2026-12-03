/* ow_string_aarch64.c - freestanding mem* for AArch64.
 *
 * With -mstrict-align the compiler may emit calls to memcpy/memmove/memset/
 * memcmp (no libc in freestanding).  These match the C standard contracts.
 */
#include <stddef.h>

void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    size_t i;
    for (i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    size_t i;
    if (d == s || n == 0) return dst;
    if (d < s) { for (i = 0; i < n; ++i) d[i] = s[i]; }
    else { for (i = n; i > 0; --i) d[i - 1] = s[i - 1]; }
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    size_t i;
    for (i = 0; i < n; ++i) d[i] = (unsigned char)c;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    size_t i;
    for (i = 0; i < n; ++i) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    }
    return 0;
}

size_t strlen(const char *s){ size_t n=0; if(!s) return 0; while(s[n]) n++; return n; }
