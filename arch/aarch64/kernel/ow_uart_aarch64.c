/* ow_uart_aarch64.c - AArch64 console: ARM PL011 UART (MMIO).
 *
 * QEMU `virt` exposes a PL011 at 0x09000000.  On real hardware the base
 * address must come from the device tree; it is a compile-time constant here
 * (OW_AARCH64_UART_BASE) because this scaffold has no DTB parser yet.
 *
 * Freestanding C99; MMIO via volatile.  No port I/O on AArch64.
 */
#include <stdint.h>

#ifndef OW_AARCH64_UART_BASE
#define OW_AARCH64_UART_BASE 0x09000000ull   /* QEMU virt PL011 */
#endif

/* PL011 register offsets. */
#define PL011_DR    0x00u   /* data */
#define PL011_FR    0x18u   /* flag */
#define PL011_IBRD  0x24u
#define PL011_FBRD  0x28u
#define PL011_LCRH  0x2Cu
#define PL011_CR    0x30u
#define PL011_IMSC  0x38u

#define PL011_FR_TXFF (1u << 5)  /* transmit FIFO full */

static volatile uint32_t *const uart_base = (volatile uint32_t *)(uintptr_t)OW_AARCH64_UART_BASE;

void ow_uart_init(void) {
    volatile uint32_t *uart = uart_base;
    /* QEMU's PL011 is already configured; configure conservatively anyway.
     * (Real hardware would set IBRD/FBRD for the UART clock; left at reset
     * values here rather than fabricating a clock rate.) */
    uart[PL011_CR / 4u] = 0x0u;          /* disable                       */
    uart[PL011_IMSC / 4u] = 0x0u;        /* mask all UART interrupts      */
    uart[PL011_LCRH / 4u] = (3u << 5);   /* 8-bit words, FIFOs enabled    */
    uart[PL011_CR / 4u] = (1u << 0) | (1u << 8) | (1u << 9); /* UARTEN|TXE|RXE */
}

void ow_uart_putc(char c) {
    volatile uint32_t *uart = uart_base;
    if (c == '\n') {
        /* CRLF for terminals. */
        while ((uart[PL011_FR / 4u] & PL011_FR_TXFF) != 0u) { }
        uart[PL011_DR / 4u] = (uint32_t)'\r';
    }
    while ((uart[PL011_FR / 4u] & PL011_FR_TXFF) != 0u) { }
    uart[PL011_DR / 4u] = (uint32_t)(unsigned char)c;
}

void ow_uart_puts(const char *s) {
    if (s == (const char *)0) return;
    while (*s) {
        ow_uart_putc(*s++);
    }
}

/* ---- HAL glue: lib/kprintf.c calls OwHalUartWriteChar/String ------------- */
void OwHalUartWriteChar(char c) { ow_uart_putc(c); }
void OwHalUartWriteString(const char *s) { ow_uart_puts(s); }

/* No PS/2 keyboard on QEMU virt AArch64 bring-up; keep shell polling safe. */
int OwHalKbdCanRead(void) { return 0; }
char OwHalKbdReadChar(void) { return 0; }
