/* ow_diag_aarch64.c - minimal OwDiagLogSoft for the AArch64 ("Arch64") slice.
 *
 * irql/ow_irql.c and kirql/ow_kirql.c emit soft priority-assertion diagnostics
 * through OwDiagLogSoft (inc/ow_diag.h).  The full BANcode diagnostic engine
 * (diag/bancode_krnl.c) is not part of this minimal slice; this provides the
 * same symbol printing a short `[SOFT]` line, matching diag/bancode_krnl.c's
 * format, nothing more.
 */
#include "ow_types.h"
#include "ow_kprintf.h"

void OwDiagLogSoft(OW_STATUS Code, const char *Detail) {
    ow_kprintf("[SOFT] S+%08X: %s\r\n", (unsigned)Code, Detail ? Detail : "");
}
