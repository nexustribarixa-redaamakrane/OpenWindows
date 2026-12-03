/* string.h - freestanding AArch64 fallback (no libc on aarch64-none-elf).
 * Sibling code (e.g. SuperUnicode suf) includes <string.h>; we provide the
 * C99 mem* declarations.  Implementations: arch/aarch64/kernel/ow_string_aarch64.c.
 */
#ifndef OW_AARCH64_FREESTANDING_STRING_H
#define OW_AARCH64_FREESTANDING_STRING_H

#include <stddef.h>

void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int   memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);

#endif
