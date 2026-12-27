/* owinitramfs.c - early boot init filesystem / init discovery (native, kernel-integrated).
 *
 * Minimal real implementation:
 * - does not create fake files;
 * - probes deterministic init locations through existing VFS/OWX validation;
 * - loads owinitramfs.owx if present (plain OWX; .owx.gz reported as unsupported).
 */
#include "../inc/ow_types.h"
#include "../inc/ow_owx.h"
#include "../inc/ow_vfs.h"
#include "../inc/ow_kprintf.h"
#include "../inc/ow_ps.h"
#include "../inc/ow_cis.h"
#include "../storage/owdisk.h"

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

static const OW_INITRAMFS_CANDIDATE k_owinitramfs[] = {
    { "F:/OpenWindows/Init/owinitramfs.owx" },
    { "/OpenWindows/Init/owinitramfs.owx" },
    { "owinitramfs.owx" },
};

static const OW_INITRAMFS_CANDIDATE k_owinitramfs_gz[] = {
    { "F:/OpenWindows/Init/owinitramfs.owx.gz" },
    { "/OpenWindows/Init/owinitramfs.owx.gz" },
    { "owinitramfs.owx.gz" },
};

static uint8_t g_initramfs_image[128 * 1024];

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

static OW_STATUS owinitramfs_try_run(void) {
    uint32_t i;
    for (i = 0; i < (uint32_t)(sizeof(k_owinitramfs_gz) / sizeof(k_owinitramfs_gz[0])); i++) {
        uint8_t hdr[4];
        uint32_t n = OwVfsReadFile(k_owinitramfs_gz[i].Path, hdr, sizeof(hdr));
        if (n > 0) {
            ow_kprintf("[INITRAMFS] found %s but gzip-compressed initramfs is not supported yet\r\n", k_owinitramfs_gz[i].Path);
            return OW_ERR_UNSUPPORTED;
        }
    }
    for (i = 0; i < (uint32_t)(sizeof(k_owinitramfs) / sizeof(k_owinitramfs[0])); i++) {
        uint32_t n = OwVfsReadFile(k_owinitramfs[i].Path, g_initramfs_image, (uint32_t)sizeof(g_initramfs_image));
        OW_PROCESS_OBJECT *proc;
        if (n < OWX_HEADER_SIZE) continue;
        if (!OwOwxValidateHeader((const owx_header_t*)g_initramfs_image, n)) {
            ow_kprintf("[INITRAMFS] %s present but invalid OWX\r\n", k_owinitramfs[i].Path);
            return OW_ERR_CORRUPT;
        }
        proc = OwPsCreateProcess("owinitramfs", 0);
        if (!proc) { ow_kprintf("[INITRAMFS] failed to create process for %s\r\n", k_owinitramfs[i].Path); return OW_ERR_INSUFFICIENT; }
        if (OwPsLoadImage(proc, g_initramfs_image, n, (uint32_t)OW_CIS_RECORD_BOOT) != OW_SUCCESS) {
            ow_kprintf("[INITRAMFS] failed to load %s\r\n", k_owinitramfs[i].Path);
            return OW_ERR_CORRUPT;
        }
        if (OwPsLaunchUserImage(proc) != OW_SUCCESS) {
            ow_kprintf("[INITRAMFS] failed to start %s\r\n", k_owinitramfs[i].Path);
            return OW_ERR_INVALID_PARAM;
        }
        ow_kprintf("[INITRAMFS] started %s\r\n", k_owinitramfs[i].Path);
        return OW_SUCCESS;
    }
    return OW_ERR_NOT_FOUND;
}

static void owinitramfs_ensure_dir_path(const char* path){
    uint32_t ino=0;
    OW_STATUS st = OwFsOwfsMkdirPath(path, &ino);
    (void)st; /* exists/already-created is fine; no fake files created */
}

static void owinitramfs_build_base_layout(void){
    /* Real base layout (directories only). No fake files. */
    if(!OwDiskOwfsMounted()) return;
    owinitramfs_ensure_dir_path("F:/OpenWindows");
    owinitramfs_ensure_dir_path("F:/OpenWindows/Init");
    owinitramfs_ensure_dir_path("F:/OpenWindows/Init/Emergency");
    owinitramfs_ensure_dir_path("F:/OpenWindows/System");
    owinitramfs_ensure_dir_path("F:/OpenWindows/System/Config");
    owinitramfs_ensure_dir_path("F:/OpenWindows/System/Bin");
    owinitramfs_ensure_dir_path("F:/OpenWindows/System/Drivers");
    owinitramfs_ensure_dir_path("F:/OpenWindows/Users");
    owinitramfs_ensure_dir_path("F:/OpenWindows/Devices");
}

OW_STATUS OwInitRamfsInitialize(void) {
    const char *p;
    uint32_t sz = 0;
    OW_STATUS st;

    owinitramfs_build_base_layout();
    st = owinitramfs_try_run();
    if (st == OW_SUCCESS) {
        /* owinitramfs.owx started as early boot stage. */
        return OW_SUCCESS;
    }
    if (st == OW_ERR_UNSUPPORTED) {
        return OW_ERR_UNSUPPORTED;
    }
    if (st != OW_ERR_NOT_FOUND) {
        /* Present but failed to load/start. */
        return st;
    }
    /* Discovery uses real VFS state; base layout creates only real directories. */
    p = OwInitRamfsFindPrimary(&sz);
    if (p) {
        ow_kprintf("[INITRAMFS] primary init: %s (%u bytes hdr probe)\r\n", p, (unsigned)sz);
        return OW_ERR_NOT_FOUND; /* no initramfs image; normal init discovery continues */
    }
    p = OwInitRamfsFindEmergency(&sz);
    if (p) {
        ow_kprintf("[INITRAMFS] emergency init: %s (%u bytes hdr probe)\r\n", p, (unsigned)sz);
        return OW_ERR_NOT_FOUND;
    }
    p = OwInitRamfsFindRescue(&sz);
    if (p) {
        ow_kprintf("[INITRAMFS] rescue shell only: %s (%u bytes hdr probe)\r\n", p, (unsigned)sz);
        return OW_ERR_NOT_FOUND;
    }
    ow_kprintf("[INITRAMFS] no init image found in deterministic locations\r\n");
    return OW_ERR_NOT_FOUND;
}
