/* ow_arch64_trace.c - INDEPENDENT minimal early PL011 tracer (AArch64 only).
 * Does NOT use ow_kprintf / OwDiagLogStarted / SuperUnicode / kfmt_out / IRQL /
 * ow_irq_save.  Raw MMIO to QEMU virt PL011 @0x09000000.  Temporary debug. */
#include <stdint.h>

__attribute__((noinline,used)) void ow_arch64_trace(const char *s) {
    volatile uint32_t *uart = (volatile uint32_t *)(uintptr_t)0x09000000ull;
    if (!s) return;
    while (*s) {
        unsigned ch = (unsigned char)*s++;
        while ((uart[0x18u / 4u] & (1u << 5)) != 0u) { }   /* TXFF */
        if (ch == '\n') { while ((uart[0x18u/4u]&(1u<<5))!=0u){} uart[0] = '\r'; }
        while ((uart[0x18u / 4u] & (1u << 5)) != 0u) { }
        uart[0] = ch;
    }
}
