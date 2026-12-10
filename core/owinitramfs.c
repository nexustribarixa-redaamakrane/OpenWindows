/* owinitramfs.c - early boot init filesystem / init discovery (native, kernel-integrated).
 *
 * Minimal real implementation:
 * - does not create fake files;
 * - probes deterministic init locations through existing VFS/OWX validation;
 * - reports which image is usable for the boot handoff.
 */
#include "../inc/ow_types.h"
#include "../inc/ow_owx.h"
#include "../inc/ow_vfs.h"
#include "../inc/ow_kprintf.h"

typedef struct {
    const char *Path;
} OW_INITRAMFS_CANDIDATE;

static const OW_INITRAMFS_CANDIDATE k_owinit_primary[] = {
    { "F:/OpenWindows/Init/owinit.owx" },
    { "/OpenWindows/Init/owinit.owx" },
    { "owinit.owx" },
};

static const OW_INITRAMFS_CANDIDATE k_owinit_emergency[] = {
    { "F:/OpenWindows/Init/Emergency/owinitv.owx" },
    { "/OpenWindows/Init/Emergency/owinitv.owx" },
    { "owinitv.owx" },
};

static const OW_INITRAMFS_CANDIDATE k_owinit_rescue[] = {
    { "F:/OpenWindows/Init/Emergency/owrs.owx" },
    { "/OpenWindows/Init/Emergency/owrs.owx" },
    { "owrs.owx" },
};

static bool owinitramfs_probe_owx(const char *Path, uint32_t *OutSize) {
    uint8_t hdr[OWX_HEADER_SIZE];
    uint32_t n;

    if (OutSize) *OutSize = 0;
    if (!Path || !Path[0]) return false;
    n = OwVfsReadFile(Path, hdr, (uint32_t)sizeof(hdr));
    if (n < OWX_HEADER_SIZE) return false;
    if (!OwOwxValidateHeader((const owx_header_t *)hdr, n)) return false;
    if (OutSize) *OutSize = n;
    return true;
}

const char *OwInitRamfsFindPrimary(uint32_t *OutSize) {
    uint32_t i;
    for (i = 0; i < (uint32_t)(sizeof(k_owinit_primary) / sizeof(k_owinit_primary[0])); i++) {
        if (owinitramfs_probe_owx(k_owinit_primary[i].Path, OutSize))
            return k_owinit_primary[i].Path;
    }
    return (const char *)0;
}

const char *OwInitRamfsFindEmergency(uint32_t *OutSize) {
    uint32_t i;
    for (i = 0; i < (uint32_t)(sizeof(k_owinit_emergency) / sizeof(k_owinit_emergency[0])); i++) {
        if (owinitramfs_probe_owx(k_owinit_emergency[i].Path, OutSize))
            return k_owinit_emergency[i].Path;
    }
    return (const char *)0;
}

const char *OwInitRamfsFindRescue(uint32_t *OutSize) {
    uint32_t i;
    for (i = 0; i < (uint32_t)(sizeof(k_owinit_rescue) / sizeof(k_owinit_rescue[0])); i++) {
        if (owinitramfs_probe_owx(k_owinit_rescue[i].Path, OutSize))
            return k_owinit_rescue[i].Path;
    }
    return (const char *)0;
}

int OwInitRamfsInitialize(void) {
    const char *p;
    uint32_t sz = 0;

    /* No fake filesystem objects are created here. Discovery only uses real VFS state. */
    p = OwInitRamfsFindPrimary(&sz);
    if (p) {
        ow_kprintf("[INITRAMFS] primary init: %s (%u bytes hdr probe)\r\n", p, (unsigned)sz);
        return 0;
    }
    p = OwInitRamfsFindEmergency(&sz);
    if (p) {
        ow_kprintf("[INITRAMFS] emergency init: %s (%u bytes hdr probe)\r\n", p, (unsigned)sz);
        return 0;
    }
    p = OwInitRamfsFindRescue(&sz);
    if (p) {
        ow_kprintf("[INITRAMFS] rescue shell only: %s (%u bytes hdr probe)\r\n", p, (unsigned)sz);
        return -1;
    }
    ow_kprintf("[INITRAMFS] no init image found in deterministic locations\r\n");
    return -1;
}
