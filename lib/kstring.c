/* kstring.c - Freestanding String Operations
 *
 * Text model: kernel strings are SUTF byte strings (SuperUnicode text
 * transport; ASCII is the one-byte subset).  Byte-oriented helpers
 * (strlen/strncpy/strtok/strchr) keep their byte contracts -- ASCII
 * delimiters can never occur inside a multibyte SUTF frame, so byte
 * scanning is framing-safe.  Comparison goes through SUSCIL
 * (stdic_string_compare over decoded codepoints, the same way a hosted
 * OS compares text through its ICU) with a byte-compare fallback for
 * invalid or long inputs; for valid SUTF the orderings coincide
 * because the encoding is order-preserving. */
#include "../inc/ow_string.h"
#include "../../superunicode/include/stdic/stdic_types.h"
#include "../../superunicode/include/stdic/stdic_string.h"
#include "../../superunicode/include/stdic/stdic_encoding.h"

size_t ow_strlen(const char* s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n] != '\0') n++;
    return n;
}

int ow_strcmp(const char* a, const char* b) {
    size_t la, lb;
    if (!a || !b) return 0;
    la = ow_strlen(a);
    lb = ow_strlen(b);
    if (la <= 63u && lb <= 63u) {
        sucs_ex_char_t ca[64];
        sucs_ex_char_t cb[64];
        size_t na = 0u, nb = 0u;
        if (stdic_encoding_decode((const uint8_t*)a, la, 0, ca,
                                  sizeof(ca) / sizeof(ca[0]), &na) == STDIC_OK &&
            stdic_encoding_decode((const uint8_t*)b, lb, 0, cb,
                                  sizeof(cb) / sizeof(cb[0]), &nb) == STDIC_OK) {
            return stdic_string_compare(ca, na, cb, nb);
        }
    }
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

int ow_strncmp(const char* a, const char* b, size_t n) {
    size_t i;
    if (!a || !b) return 0;
    for (i = 0; i < n && a[i] && a[i] == b[i]; i++) {}
    if (i == n) return 0;
    return (unsigned char)a[i] - (unsigned char)b[i];
}

const char* ow_strchr(const char* s, char c) {
    if (!s) return (void*)0;
    while (*s) {
        if (*s == c) return s;
        s++;
    }
    return (c == '\0') ? s : (void*)0;
}

char* ow_strncpy(char* dst, const char* src, size_t n) {
    size_t i;
    if (!dst || !src) return dst;
    for (i = 0; i < n && src[i]; i++) dst[i] = src[i];
    for (; i < n; i++) dst[i] = '\0';
    return dst;
}

static int ow_isspace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

char* ow_strtok(char* str, const char* delim) {
    static char* state = (void*)0;
    char* start;
    if (!delim) delim = " ";
    if (str) state = str;
    if (!state) return (void*)0;
    while (*state) {
        const char* d = delim;
        bool is_delim = false;
        while (*d) {
            if (*state == *d) { is_delim = true; break; }
            d++;
        }
        if (!is_delim) break;
        state++;
    }
    if (!*state) { state = (void*)0; return (void*)0; }
    start = state;
    while (*state) {
        const char* d = delim;
        while (*d) {
            if (*state == *d) {
                *state = '\0';
                state++;
                return start;
            }
            d++;
        }
        state++;
    }
    return start;
}

size_t ow_strcspn(const char* s, const char* reject) {
    size_t count = 0;
    const char* r;
    if (!s || !reject) return 0;
    while (*s) {
        r = reject;
        while (*r) {
            if (*s == *r) return count;
            r++;
        }
        count++;
        s++;
    }
    return count;
}

uint32_t ow_atoi(const char* s) {
    uint32_t result = 0;
    bool neg = false;
    if (!s) return 0;
    while (ow_isspace(*s)) s++;
    if (*s == '-') { neg = true; s++; }
    else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') {
        result = result * 10 + (uint32_t)(*s - '0');
        s++;
    }
    return neg ? (uint32_t)(-(int32_t)result) : result;
}

uint64_t ow_strtoull(const char* s, char** end, uint32_t base) {
    uint64_t result = 0;
    if (!s) { if (end) *end = (char*)s; return 0; }
    while (ow_isspace(*s)) s++;
    if (base == 0) {
        if (*s == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
        else if (*s == '0') { base = 8; s++; }
        else { base = 10; }
    } else if (base == 16 && *s == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    while (*s) {
        uint64_t digit;
        if (*s >= '0' && *s <= '9') digit = (uint64_t)(*s - '0');
        else if (*s >= 'a' && *s <= 'f') digit = 10 + (uint64_t)(*s - 'a');
        else if (*s >= 'A' && *s <= 'F') digit = 10 + (uint64_t)(*s - 'A');
        else break;
        if (digit >= base) break;
        /* Saturate on overflow, as strtoull does: a literal larger than
         * UINT64_MAX must read back as UINT64_MAX, not as an arbitrary low
         * value.  Without this, `alloc 18446744073709551617` wrapped to 1,
         * allocated a single page, and reported "(1 bytes)". */
        if (result > (((uint64_t)-1 - digit) / base)) {
            result = (uint64_t)-1;
        } else {
            result = result * base + digit;
        }
        s++;
    }
    if (end) *end = (char*)s;
    return result;
}
