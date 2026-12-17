/* comcode.h - BANcode comcode codes */
/* AUTO-GENERATED - DO NOT EDIT */
#ifndef BANCODE_COMCODE_H
#define BANCODE_COMCODE_H

#include <stdint.h>

/* IPC events, bus orchestration, hardware handshakes, driver attachment, control plane signals; also success reports. May be printable; useful when showing the glyph of the error, not just its codename or codepoint. */
/* Range: 0x0011AC00 - 0x0011ADFF */

typedef enum bancode_comcode_e {
    COMCODE_HAL_INITIALIZED        = 0x0011AC01U,
    COMCODE_PML4_BUILT             = 0x0011AC02U,
    COMCODE_OBJ_MANAGER_READY      = 0x0011AC03U,
    COMCODE_VFS_PRIMARY_MOUNTED    = 0x0011AC04U,
    COMCODE_VFS_SECURE_MOUNTED     = 0x0011AC05U,
    COMCODE_NETWORK_ONLINE         = 0x0011AC06U,
    COMCODE_SENTINEL_ONLINE        = 0x0011AC07U,
    COMCODE_SYSCALL_GATEWAY_READY  = 0x0011AC08U,
    COMCODE_BOOT_COMPLETE          = 0x0011AC09U,
    COMCODE_RUNLEVEL_TABLE_READY   = 0x0011AC0AU,
    COMCODE_RUNLEVEL_TRANSITION    = 0x0011AC0BU,
    COMCODE_ACPI_TABLES_READY      = 0x0011AC0CU,
    COMCODE_RC_SHUTDOWN_RUN        = 0x0011AC0DU,
    COMCODE_ACPI_POWEROFF          = 0x0011AC0EU,
    COMCODE_PS_READY               = 0x0011AC0FU,
    COMCODE_PS_SCHEDULER_RUNNING   = 0x0011AC10U,
    COMCODE_OWINIT_PROCESS_CREATED = 0x0011AC11U,
    COMCODE_OWINIT_IMAGE_LOADED    = 0x0011AC12U,
    COMCODE_CIS_ONLINE             = 0x0011AC13U,
    COMCODE_KDB_READY              = 0x0011AC14U,
    COMCODE_OWKSAN_READY           = 0x0011AC15U,
    COMCODE_DEVICE_ENUMERATED      = 0x0011AC16U,
    COMCODE_DRIVER_LOADED          = 0x0011AC17U,
    COMCODE_SERVICE_STARTED        = 0x0011AC18U
} bancode_comcode_e;

#endif /* BANCODE_COMCODE_H */
