/* softcode.h - BANcode softcode codes */
/* AUTO-GENERATED - DO NOT EDIT */
#ifndef BANCODE_SOFTCODE_H
#define BANCODE_SOFTCODE_H

#include <stdint.h>

/* Soft recovery, fault containment, cache reconciliation, self-healing routines; also soft errors. May be printable; useful when showing the glyph of the error, not just its codename or codepoint. */
/* Range: 0x0011AE00 - 0x0011AEFF */

typedef enum bancode_softcode_e {
    SOFTCODE_STACK_ALIGNMENT_FAULT = 0x0011AE00U,
    SOFTCODE_UNDEFINED_INSTRUCTION = 0x0011AE01U,
    SOFTCODE_DRIVER_HOOK_BLOCKED   = 0x0011AE02U,
    SOFTCODE_PRIORITY_ASSERTION    = 0x0011AE03U,
    SOFTCODE_GUARD_PAGE_HIT        = 0x0011AE04U,
    SOFTCODE_POOL_TRIM             = 0x0011AE05U,
    SOFTCODE_IO_RETRY              = 0x0011AE06U
} bancode_softcode_e;

#endif /* BANCODE_SOFTCODE_H */
