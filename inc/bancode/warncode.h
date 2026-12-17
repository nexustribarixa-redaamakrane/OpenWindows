/* warncode.h - BANcode warncode codes */
/* AUTO-GENERATED - DO NOT EDIT */
#ifndef BANCODE_WARNCODE_H
#define BANCODE_WARNCODE_H

#include <stdint.h>

/* Non-fatal telemetry; threshold alerts, degraded performance, predictive maintenance. May be printable; useful when showing the glyph of the error, not just its codename or codepoint. */
/* Range: 0x0011A800 - 0x0011ABFF */

typedef enum bancode_warncode_e {
    WARNCODE_PNP_RESOURCE_CONFLICT      = 0x0011A800U,
    WARNCODE_DRIVER_UNSIGNED = 0x0011A801U,
    WARNCODE_RUNLEVEL_FEATURE_SKIPPED = 0x0011A802U,
    WARNCODE_ACPI_NOT_FOUND       = 0x0011A803U,
    WARNCODE_RC_DIRECTIVE_IGNORED   = 0x0011A804U,
    WARNCODE_OWINIT_EMERGENCY = 0x0011A805U,
    WARNCODE_KDB_UNAVAILABLE      = 0x0011A806U,
    WARNCODE_OWKSAN_UNAVAILABLE = 0x0011A807U
} bancode_warncode_e;

#endif /* BANCODE_WARNCODE_H */
