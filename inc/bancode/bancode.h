/* bancode.h - BANcode bancode codes */
/* AUTO-GENERATED - DO NOT EDIT */
#ifndef BANCODE_BANCODE_H
#define BANCODE_BANCODE_H

#include <stdint.h>

/* Unrecoverable critical panics, hardware faults, fatal exceptions. May be printable; useful when showing the glyph of the error, not just its codename or codepoint. */
/* Range: 0x0011A000 - 0x0011A7FF */

typedef enum bancode_bancode_e {
    BANCODE_PAGE_FAULT_FATAL           = 0x0011A000U,
    BANCODE_SENTINEL_INTEGRITY_FAIL    = 0x0011A001U,
    BANCODE_TIER_EXTENSION_VIOLATION   = 0x0011A002U,
    BANCODE_ALPC_TRIPLE_FAULT          = 0x0011A003U,
    BANCODE_VFS_CORRUPT                = 0x0011A004U,
    BANCODE_OWINIT_MISSING             = 0x0011A005U,
    BANCODE_OWINIT_FAILED              = 0x0011A006U,
    BANCODE_IRQL_NOT_LESS_OR_EQUAL     = 0x0011A008U,
    BANCODE_KERNEL_STACK_OVERFLOW      = 0x0011A009U,
    BANCODE_MEMORY_MANAGEMENT          = 0x0011A00AU,
    BANCODE_BAD_POOL_HEADER            = 0x0011A00BU,
    BANCODE_SYSTEM_SERVICE_EXCEPTION   = 0x0011A00CU,
    BANCODE_CRITICAL_OBJECT_CORRUPTION = 0x0011A00DU
} bancode_bancode_e;

#endif /* BANCODE_BANCODE_H */
