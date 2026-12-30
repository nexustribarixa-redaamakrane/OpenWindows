/* owdisk.c - OpenWindows-Storage ecosystem integration
 * OWFS volume on the primary RAM disk, USFS volume on the secure disk. */
#include "../inc/ow_types.h"
#include "../inc/ow_hal.h"
#include "../inc/ow_owx.h"
#include "../inc/ow_string.h"
#include "../inc/ow_kprintf.h"
#include "../inc/ow_superunicode.h"
#include "owdisk.h"
#include "../inc/ow_mem.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "owfs.h"
#include "usfs.h"
#include "ow_sec.h"

static owfs_superblock_t g_owfs_sb;
static bool g_owfs_formatted;
static bool g_owfs_mounted;

static usfs_superblock_t g_usfs_sb;
static bool g_usfs_formatted;
static bool g_usfs_mounted;

static OW_STATUS map_owfs(owfs_status_t st) {
    return (OW_STATUS)st;   /* OWFS_OK == 0 == OW_SUCCESS */
}

OW_STATUS OwFsOwfsFormat(const uint8_t* label, uint32_t label_len) {
    htl_device_t* dev;
    owfs_status_t st;
    if (!label) return (OW_STATUS)OWFS_ERR_INVALID_PARAM;
    dev = OwHalGetPrimaryDisk();
    st = owfs_format_volume(dev, dev->total_blocks, label, label_len);
    if (st != OWFS_OK) return (OW_STATUS)st;
    g_owfs_formatted = true;
    g_owfs_mounted = false;
    st = owfs_superblock_read(dev, &g_owfs_sb);
    return map_owfs(st);
}

OW_STATUS OwFsOwfsMount(void) {
    htl_device_t* dev;
    owfs_status_t st;
    if (g_owfs_mounted) return OW_SUCCESS;
    if (!g_owfs_formatted) {
        st = OwFsOwfsFormat((const uint8_t*)"OWINIT", 6);
        if (st != OW_SUCCESS) return st;
    }
    dev = OwHalGetPrimaryDisk();
    st = owfs_mount(dev, &g_owfs_sb);
    if (st != OWFS_OK) return (OW_STATUS)st;
    g_owfs_mounted = true;
    return OW_SUCCESS;
}

OW_STATUS OwFsOwfsUnmount(void) {
    htl_device_t* dev;
    owfs_status_t st;
    if (!g_owfs_mounted) return OW_SUCCESS;
    dev = OwHalGetPrimaryDisk();
    st = owfs_unmount(dev, &g_owfs_sb);
    g_owfs_mounted = false;
    return map_owfs(st);
}

static OW_STATUS owfs_name_to_inode(const char* name, uint32_t* out_inode) {
    htl_device_t* dev = OwHalGetPrimaryDisk();
    owfs_status_t st;
    if (!g_owfs_formatted || !g_owfs_mounted) return (OW_STATUS)OWFS_ERR_IO;
    st = owfs_catalog_lookup(dev, &g_owfs_sb, OWFS_ROOT_INODE,
                             (const uint8_t*)name, (size_t)ow_strlen(name),
                             out_inode);
    return map_owfs(st);
}

OW_STATUS OwFsOwfsMkdir(const char* name, uint32_t* out_inode) {
    htl_device_t* dev = OwHalGetPrimaryDisk();
    owfs_status_t st;
    if (!g_owfs_formatted || !g_owfs_mounted) return (OW_STATUS)OWFS_ERR_IO;
    st = owfs_catalog_mkdir(dev, &g_owfs_sb, OWFS_ROOT_INODE,
                            (const uint8_t*)name, (size_t)ow_strlen(name),
                            out_inode);
    return map_owfs(st);
}

OW_STATUS OwFsOwfsMkdirPath(const char* path, uint32_t* out_inode) {
    htl_device_t* dev;
    const char* p;
    uint32_t parent = OWFS_ROOT_INODE;
    uint32_t ino = OWFS_ROOT_INODE;
    char name[64];
    uint32_t ni;
    owfs_status_t st;

    if (out_inode) *out_inode = 0;
    if (!path || !path[0]) return (OW_STATUS)OWFS_ERR_INVALID_PARAM;
    if (!g_owfs_formatted || !g_owfs_mounted) return (OW_STATUS)OWFS_ERR_IO;
    dev = OwHalGetPrimaryDisk();
    p = path;
    /* accept F:/OpenWindows/... or /OpenWindows/... */
    if ((p[0] == 'F' || p[0] == 'f') && p[1] == ':' ) p += 2;
    while (*p == '/') p++;
    if (*p == 0) return (OW_STATUS)OWFS_ERR_INVALID_PARAM;

    while (*p) {
        ni = 0;
        while (*p && *p != '/' && ni < (uint32_t)sizeof(name) - 1) name[ni++] = *p++;
        name[ni] = 0;
        while (*p == '/') p++;
        if (ni == 0) continue;

        st = owfs_catalog_lookup(dev, &g_owfs_sb, parent,
                                 (const uint8_t*)name, (size_t)ni, &ino);
        if (st != OWFS_OK) {
            st = owfs_catalog_mkdir(dev, &g_owfs_sb, parent,
                                    (const uint8_t*)name, (size_t)ni, &ino);
            if (st != OWFS_OK) return map_owfs(st);
        }
        parent = ino;
    }
    if (out_inode) *out_inode = ino;
    return OW_SUCCESS;
}

OW_STATUS OwFsOwfsCreate(const char* name, uint32_t* out_inode) {
    htl_device_t* dev = OwHalGetPrimaryDisk();
    owfs_status_t st;
    if (!g_owfs_formatted || !g_owfs_mounted) return (OW_STATUS)OWFS_ERR_IO;
    st = owfs_catalog_create(dev, &g_owfs_sb, OWFS_ROOT_INODE,
                             (const uint8_t*)name, (size_t)ow_strlen(name),
                             out_inode);
    return map_owfs(st);
}

OW_STATUS OwFsOwfsCreateRestricted(const char* name, uint16_t permissions,
                                   uint8_t security_flags,
                                   const uint8_t* data, uint32_t len) {
    htl_device_t* dev = OwHalGetPrimaryDisk();
    owfs_inode_t inode;
    uint32_t inode_num = 0;
    uint32_t written = 0;
    ow_identity_t saved;
    ow_identity_t root;
    owfs_status_t st;

    if (!name || !g_owfs_formatted || !g_owfs_mounted)
        return (OW_STATUS)OWFS_ERR_IO;

    /* owfs_inode_alloc records the owner from the CURRENT identity, so pin the
     * identity to the superuser across the create; otherwise a caller running as
     * an unprivileged principal would create a file it could never hide from
     * itself.  Restore the caller's identity on every exit path. */
    root.uid = 0u;
    root.gid = 0u;
    saved = ow_sec_current();
    ow_sec_set_identity(&root);

    st = owfs_catalog_create(dev, &g_owfs_sb, OWFS_ROOT_INODE,
                             (const uint8_t*)name, (size_t)ow_strlen(name),
                             &inode_num);
    if (st != OWFS_OK) {
        ow_sec_set_identity(&saved);
        return map_owfs(st);
    }

    /* Rewrite the inode's protection before any content lands: mode and flags
     * describe the object, not a step applied to it afterwards. */
    st = owfs_inode_read(dev, &g_owfs_sb, inode_num, &inode);
    if (st == OWFS_OK) {
        inode.permissions = permissions;
        inode.owner_uid = (uint16_t)root.uid;
        inode.owner_gid = (uint16_t)root.gid;
        inode.security_flags = security_flags;
        st = owfs_inode_write(dev, &g_owfs_sb, inode_num, &inode);
    }
    if (st == OWFS_OK && data != NULL && len != 0u) {
        st = owfs_file_write(dev, &g_owfs_sb, &inode, inode_num,
                             data, 0, len, &written);
    }

    ow_sec_set_identity(&saved);
    return map_owfs(st);
}

OW_STATUS OwFsOwfsWrite(const char* name, const uint8_t* data, uint32_t len) {
    htl_device_t* dev = OwHalGetPrimaryDisk();
    owfs_inode_t inode;
    uint32_t inode_num = 0;
    uint32_t written = 0;
    owfs_status_t st;

    if (!g_owfs_formatted || !g_owfs_mounted) return (OW_STATUS)OWFS_ERR_IO;
    st = owfs_name_to_inode(name, &inode_num);
    if (st != OW_SUCCESS) return st;
    st = owfs_inode_read(dev, &g_owfs_sb, inode_num, &inode);
    if (st != OWFS_OK) return (OW_STATUS)st;
    st = owfs_file_write(dev, &g_owfs_sb, &inode, inode_num,
                         data, 0, len, &written);
    if (st != OWFS_OK) return (OW_STATUS)st;
    return OW_SUCCESS;
}

OW_STATUS OwFsOwfsReadOffset(const char* name, uint8_t* buf, uint32_t offset,
                             uint32_t cap, uint32_t* out_read) {
    htl_device_t* dev = OwHalGetPrimaryDisk();
    owfs_inode_t inode;
    uint32_t inode_num = 0;
    owfs_status_t st;

    if (!g_owfs_formatted || !g_owfs_mounted) return (OW_STATUS)OWFS_ERR_IO;
    st = owfs_name_to_inode(name, &inode_num);
    if (st != OW_SUCCESS) return st;
    st = owfs_inode_read(dev, &g_owfs_sb, inode_num, &inode);
    if (st != OWFS_OK) return (OW_STATUS)st;
    st = owfs_file_read(dev, &g_owfs_sb, &inode, buf, offset, cap, out_read);
    return map_owfs(st);
}

OW_STATUS OwFsOwfsRead(const char* name, uint8_t* buf, uint32_t cap,
                       uint32_t* out_read) {
    return OwFsOwfsReadOffset(name, buf, 0, cap, out_read);
}

/* Shared body for OwFsOwfsList / OwFsOwfsListIn / OwFsOwfsListFiltered:
 * enumerate one catalog, print each visible (and, when a pattern is
 * given, regex-matching) entry, and report the printed count. */
static OW_STATUS owfs_list_catalog(uint32_t catalog_inode, uint32_t* out_count,
                                   const uint8_t* pattern,
                                   uint32_t pattern_length) {
    htl_device_t* dev = OwHalGetPrimaryDisk();
    owfs_catalog_entry_t entries[OWFS_ENTRIES_PER_BLOCK];
    uint32_t count = 0;
    uint32_t i;
    owfs_status_t st;

    if (out_count) *out_count = 0;
    if (!g_owfs_formatted || !g_owfs_mounted) return (OW_STATUS)OWFS_ERR_IO;
    st = owfs_catalog_list(dev, &g_owfs_sb, catalog_inode,
                           entries, OWFS_ENTRIES_PER_BLOCK, &count);
    if (st != OWFS_OK) return (OW_STATUS)st;
    /* Directory order is SUSICL collation order (root locale), not raw
     * catalog order: names are SUTF byte strings compared as SUCS text. */
    for (i = 1; i < count; i++) {
        owfs_catalog_entry_t key = entries[i];
        uint32_t j = i;
        while (j > 0 && OwSuperUnicodeCollateCompare(
                            entries[j - 1].name, entries[j - 1].name_length,
                            key.name, key.name_length) > 0) {
            ow_memcpy(&entries[j], &entries[j - 1], sizeof(entries[j]));
            j--;
        }
        ow_memcpy(&entries[j], &key, sizeof(entries[j]));
    }
    {
        uint32_t printed = 0;
        for (i = 0; i < count; i++) {
            if (pattern) {
                bool matched = false;
                if (OwSuperUnicodeRegexTest(
                        pattern, pattern_length, entries[i].name,
                        entries[i].name_length, &matched) &&
                    !matched) {
                    continue;
                }
            }
            ow_kprintf("  [%s] %s (ino %u)\r\n",
                       entries[i].entry_type == OWFS_ENTRY_CATALOG ? "DIR " : "FILE",
                       (const char*)entries[i].name, entries[i].inode_number);
            printed++;
        }
        if (out_count) *out_count = printed;
    }
    return OW_SUCCESS;
}

OW_STATUS OwFsOwfsList(uint32_t* out_count) {
    return owfs_list_catalog((uint32_t)OWFS_ROOT_INODE, out_count,
                             (const uint8_t*)0, 0);
}

OW_STATUS OwFsOwfsListIn(uint32_t inode, uint32_t* out_count) {
    return owfs_list_catalog(inode, out_count, (const uint8_t*)0, 0);
}

OW_STATUS OwFsOwfsListFiltered(uint32_t inode, const uint8_t* pattern,
                               uint32_t pattern_length,
                               uint32_t* out_count) {
    if (!pattern || pattern_length == 0u) return (OW_STATUS)OWFS_ERR_INVALID_PARAM;
    return owfs_list_catalog(inode, out_count, pattern, pattern_length);
}

OW_STATUS OwFsOwfsEnumIn(uint32_t catalog_inode, OWFS_ENUM_ENTRY* out_entries,
                         uint32_t max_entries, uint32_t* out_count) {
    htl_device_t* dev = OwHalGetPrimaryDisk();
    owfs_catalog_entry_t entries[OWFS_ENTRIES_PER_BLOCK];
    uint32_t count = 0;
    uint32_t i, written = 0;
    owfs_status_t st;

    if (out_count) *out_count = 0;
    if (!g_owfs_formatted || !g_owfs_mounted) return (OW_STATUS)OWFS_ERR_IO;
    st = owfs_catalog_list(dev, &g_owfs_sb, catalog_inode,
                           entries, OWFS_ENTRIES_PER_BLOCK, &count);
    if (st != OWFS_OK) return (OW_STATUS)st;
    for (i = 1; i < count; i++) {
        owfs_catalog_entry_t key = entries[i];
        uint32_t j = i;
        while (j > 0 && OwSuperUnicodeCollateCompare(
                            entries[j - 1].name, entries[j - 1].name_length,
                            key.name, key.name_length) > 0) {
            ow_memcpy(&entries[j], &entries[j - 1], sizeof(entries[j]));
            j--;
        }
        ow_memcpy(&entries[j], &key, sizeof(entries[j]));
    }
    for (i = 0; i < count && written < max_entries; i++) {
        uint32_t nlen = entries[i].name_length;
        uint32_t k;
        owfs_inode_t inode;
        if (nlen >= sizeof(out_entries[written].Name)) nlen = (uint32_t)sizeof(out_entries[written].Name) - 1u;
        for (k = 0; k < nlen; k++) out_entries[written].Name[k] = (char)entries[i].name[k];
        out_entries[written].Name[nlen] = '\0';
        out_entries[written].Inode = entries[i].inode_number;
        out_entries[written].EntryType = entries[i].entry_type;
        out_entries[written].IsDir = (entries[i].entry_type == OWFS_ENTRY_CATALOG);
        out_entries[written].SizeBytes = 0;
        out_entries[written].CreatedTimestamp = 0;
        out_entries[written].ModifiedTimestamp = 0;
        out_entries[written].Permissions = 0;
        out_entries[written].OwnerUid = 0;
        out_entries[written].OwnerGid = 0;
        out_entries[written].SecurityFlags = 0;
        if (owfs_inode_read(dev, &g_owfs_sb, entries[i].inode_number, &inode) == OWFS_OK) {
            out_entries[written].SizeBytes = inode.size_bytes;
            out_entries[written].CreatedTimestamp = inode.created_timestamp;
            out_entries[written].ModifiedTimestamp = inode.modified_timestamp;
            out_entries[written].Permissions = inode.permissions;
            out_entries[written].OwnerUid = inode.owner_uid;
            out_entries[written].OwnerGid = inode.owner_gid;
            out_entries[written].SecurityFlags = inode.security_flags;
        }
        written++;
    }
    if (out_count) *out_count = written;
    return OW_SUCCESS;
}

uint32_t OwFsOwfsRootInode(void) { return (uint32_t)OWFS_ROOT_INODE; }

OW_STATUS OwFsOwfsLookupIn(uint32_t parent_inode, const char* name,
                           uint32_t* out_inode, bool* out_is_dir) {
    htl_device_t* dev = OwHalGetPrimaryDisk();
    owfs_inode_t inode;
    uint32_t ino = 0;
    owfs_status_t st;

    if (!name || !out_inode) return (OW_STATUS)OWFS_ERR_INVALID_PARAM;
    if (!g_owfs_formatted || !g_owfs_mounted) return (OW_STATUS)OWFS_ERR_IO;
    st = owfs_catalog_lookup(dev, &g_owfs_sb, parent_inode,
                             (const uint8_t*)name, (size_t)ow_strlen(name),
                             &ino);
    if (st != OWFS_OK) return (OW_STATUS)st;
    if (out_is_dir) {
        st = owfs_inode_read(dev, &g_owfs_sb, ino, &inode);
        *out_is_dir = (st == OWFS_OK) &&
                      ((inode.entry_type & OWFS_ENTRY_CATALOG) != 0);
    }
    *out_inode = ino;
    return OW_SUCCESS;
}

OW_STATUS OwFsOwfsGetParent(uint32_t inode, uint32_t* out_parent) {
    htl_device_t* dev = OwHalGetPrimaryDisk();
    owfs_inode_t ino;
    owfs_status_t st;

    if (!out_parent) return (OW_STATUS)OWFS_ERR_INVALID_PARAM;
    if (!g_owfs_formatted || !g_owfs_mounted) return (OW_STATUS)OWFS_ERR_IO;
    st = owfs_inode_read(dev, &g_owfs_sb, inode, &ino);
    if (st != OWFS_OK) return (OW_STATUS)st;
    *out_parent = ino.parent_inode;
    return OW_SUCCESS;
}

OW_STATUS OwFsOwfsDelete(const char* name) {
    htl_device_t* dev;
    uint32_t ino = 0;
    owfs_status_t st;

    if (!name) return (OW_STATUS)OWFS_ERR_INVALID_PARAM;
    if (!g_owfs_formatted || !g_owfs_mounted) return (OW_STATUS)OWFS_ERR_IO;
    dev = OwHalGetPrimaryDisk();
    st = owfs_catalog_lookup(dev, &g_owfs_sb, OWFS_ROOT_INODE,
                             (const uint8_t*)name, (size_t)ow_strlen(name),
                             &ino);
    if (st != OWFS_OK) return (OW_STATUS)st;
    st = owfs_catalog_remove(dev, &g_owfs_sb, OWFS_ROOT_INODE,
                             (const uint8_t*)name, (size_t)ow_strlen(name));
    if (st != OWFS_OK) return (OW_STATUS)st;
    /* The catalog entry is gone; release the inode (and its data blocks) so
     * repeated create/delete cycles do not exhaust the inode table.  A failure
     * here is a space leak, not a failed unlink, so it is deliberately not
     * propagated. */
    (void)owfs_inode_free(dev, &g_owfs_sb, ino);
    return OW_SUCCESS;
}

uint32_t OwFsOwfsFreeBlocks(void) {
    return g_owfs_formatted ? g_owfs_sb.free_blocks : 0u;
}

OW_STATUS OwFsOwfsSetOwner(const char* name, uint16_t uid, uint16_t gid) {
    htl_device_t* dev;
    owfs_inode_t inode;
    uint32_t ino = 0;
    owfs_status_t st;

    if (!name) return (OW_STATUS)OWFS_ERR_INVALID_PARAM;
    if (!g_owfs_formatted || !g_owfs_mounted) return (OW_STATUS)OWFS_ERR_IO;
    dev = OwHalGetPrimaryDisk();
    st = owfs_catalog_lookup(dev, &g_owfs_sb, OWFS_ROOT_INODE,
                             (const uint8_t*)name, (size_t)ow_strlen(name),
                             &ino);
    if (st != OWFS_OK) return map_owfs(st);
    st = owfs_inode_read(dev, &g_owfs_sb, ino, &inode);
    if (st != OWFS_OK) return map_owfs(st);
    inode.owner_uid = uid;
    inode.owner_gid = gid;
    inode.checksum = owfs_inode_compute_checksum(&inode);
    st = owfs_inode_write(dev, &g_owfs_sb, ino, &inode);
    return map_owfs(st);
}

OW_STATUS OwFsUsfsFormat(const uint8_t* label, uint32_t label_len) {
    htl_device_t* dev;
    usfs_status_t st;
    if (!label) return (OW_STATUS)USFS_ERR_INVALID_PARAM;
    dev = OwHalGetSecureDisk();
    st = usfs_format_volume(dev, dev->total_blocks, label, label_len);
    if (st != USFS_OK) return (OW_STATUS)st;
    g_usfs_formatted = true;
    g_usfs_mounted = false;
    st = usfs_superblock_read(dev, &g_usfs_sb);
    return (st == USFS_OK) ? OW_SUCCESS : (OW_STATUS)st;
}

OW_STATUS OwFsUsfsMount(void) {
    htl_device_t* dev;
    usfs_status_t st;
    if (g_usfs_mounted) return OW_SUCCESS;
    if (!g_usfs_formatted) {
        st = OwFsUsfsFormat((const uint8_t*)"USFS", 4);
        if (st != OW_SUCCESS) return st;
    }
    dev = OwHalGetSecureDisk();
    st = usfs_mount(dev, &g_usfs_sb);
    if (st != USFS_OK) return (OW_STATUS)st;
    g_usfs_mounted = true;
    return OW_SUCCESS;
}

OW_STATUS OwFsUsfsUnmount(void) {
    htl_device_t* dev;
    usfs_status_t st;
    if (!g_usfs_mounted) return OW_SUCCESS;
    dev = OwHalGetSecureDisk();
    st = usfs_unmount(dev, &g_usfs_sb);
    g_usfs_mounted = false;
    return (st == USFS_OK) ? OW_SUCCESS : (OW_STATUS)st;
}

uint32_t OwFsUsfsFreeBlocks(void) {
    return g_usfs_formatted ? g_usfs_sb.free_blocks : 0u;
}

bool OwDiskOwfsMounted(void) { return g_owfs_mounted; }
bool OwDiskUsfsMounted(void) { return g_usfs_mounted; }

/* ====================================================================== */
/* Test-image userspace provisioners                                     */
/* ====================================================================== */
/* Three separate weak hooks rather than one "seed everything" hook, because
 * the three boot states are told apart by exactly which images a build carries:
 *
 *   owinit + owinitv + owrs   -> state 1, the normal test image
 *   owinitv + owrs only       -> state 2, the emergency image
 *   none                      -> state 3, the validation image
 *
 * A single hook with a mode argument would put that choice in a runtime flag
 * that a build could get wrong silently; three objects put it in the link line,
 * where the image a target produces is readable directly off the target's own
 * recipe.  Each hook creates and writes ONE image into the empty volume and
 * reports whether it did.
 *
 * The normal QEMU multiboot and floppy images link all three.  The production
 * hard-disk image (openwinkrnl.owx / openwinkrnl.vdi) links none, and gets the
 * weak defaults defined below: hooks that exist and do nothing, so a stock
 * volume has no user-mode init and no emergency userspace, which is state 3 and
 * a panic.  The defaults are weak so that linking a real seed object simply
 * overrides them -- the link line, not a runtime flag, is what selects the boot
 * image set. */
__attribute__((weak)) bool OwDiskSeedTestOwinit(void)  { return false; }
__attribute__((weak)) bool OwDiskSeedTestOwinitv(void) { return false; }
__attribute__((weak)) bool OwDiskSeedTestOwrs(void)    { return false; }
__attribute__((weak)) bool OwDiskSeedTestOwsh(void)   { return false; }

/* openwinkrnl.chk is not one of the three userspace images, so it is seeded
 * separately and unconditionally rather than being hung off one of them.  Every
 * seeded test image needs it: the kernel-integrity phase (before the init
 * hand-off) reads it off the volume and halts with a fatal integrity code if it
 * is absent, so a test image that forgets this fixture halts looking like
 * tampering before any userspace runs.  It was previously written by
 * owinit_seed.c, which is why the emergency image -- seeded without owinit.owx
 * -- failed the integrity phase. */
__attribute__((weak)) bool OwDiskSeedTestChk(void)     { return false; }

/* crash.bdmp is likewise a volume-level fixture, not an image hook: it is a
 * protected root-owned artifact the bancat decoder reads, and only the bancat
 * test image links a real seeder for it.  Defined weak so a stock or multiboot
 * image simply has no dump, which is the correct state for a machine that has
 * not crashed. */
__attribute__((weak)) bool OwDiskSeedTestBdmp(void)    { return false; }

/* One-shot guard per hook: the provisioner must not rewrite an image that the
 * volume already carries, and a failed seed must not turn into a retry loop
 * inside the survey. */
static bool g_seeded_owinit;
static bool g_seeded_owinitv;
static bool g_seeded_owrs;
static bool g_seeded_chk;
static bool g_seeded_bdmp;

static bool owdisk_run_seed(bool (*hook)(void), bool* already) {
    if (!hook) return false;
    if (already && *already) return false;   /* attempted once already */
    if (already) *already = true;
    return hook();
}

/* ====================================================================== */
/* Userspace image survey                                                 */
/* ====================================================================== */
/* Header survey buffer.  Static, like every other staging pool in this kernel:
 * there is no dynamic heap to allocate from.  It is the same size as the
 * hand-off pool in core/main.c for the reason given on OW_USERSPACE_IMAGE_MAX
 * -- the survey must not be able to read past what the loader can read. */
static uint8_t g_owprobe_pool[OW_USERSPACE_IMAGE_MAX];

/* Survey one image.  `present` and `valid` are reported separately because they
 * answer different questions: "is it on the volume" and "could the loader enter
 * it".  A corrupted owinit.owx must be distinguishable from an absent one, or
 * the boot log cannot tell an operator whether to look for a missing file or a
 * damaged one. */
static void owdisk_probe_image(const char* name, bool (*seed)(void),
                               bool* seeded, bool* present, bool* valid,
                               OW_STATUS* status) {
    uint32_t inode = 0;
    uint32_t len = 0;
    OW_STATUS st;
    const owx_header_t* hdr;

    *present = false;
    *valid = false;
    *status = OW_ERR_NOT_FOUND;

    if (!g_owfs_formatted || !g_owfs_mounted) return;

    /* Catalog presence.  A test build gets one chance to provision the image
     * into the freshly formatted volume before the answer is given. */
    st = owfs_name_to_inode(name, &inode);
    if (st != OW_SUCCESS) {
        if (owdisk_run_seed(seed, seeded)) {
            st = owfs_name_to_inode(name, &inode);
        }
    }
    if (st != OW_SUCCESS) return;
    *present = true;

    /* Usability.  Read the image and hold it to exactly the verdict the
     * hand-off will act on: the loader's own structural gate PLUS the
     * whole-image CRC32c check.  A volume whose owinit is truncated,
     * garbage-filled or bit-rotted is classified unusable HERE, instead of being
     * discovered to be so by a failed hand-off that has already committed to
     * calling this machine healthy. */
    st = OwFsOwfsRead(name, g_owprobe_pool, (uint32_t)sizeof(g_owprobe_pool),
                      &len);
    if (!ow_status_success(st)) {
        *status = st;
        return;
    }
    if (len == 0u) {
        *status = OW_ERR_NOT_FOUND;
        return;
    }
    /* No length check against the pool: owfs_file_read() clamps the request to
     * the inode size and the capacity, so `len` cannot exceed the buffer. */
    if (len < 4u) {
        *status = OW_ERR_CORRUPT;
        ow_kprintf("[OWINIT] %s: %u byte(s) is not an image of any kind\r\n",
                   name, (unsigned)len);
        return;
    }

    hdr = (const owx_header_t*)(const void*)g_owprobe_pool;
    if (!OwOwxImageIsLoadable(hdr, len)) {
        /* Separate the two structural verdicts: "these bytes are not an OWX1
         * image" and "this is an OWX1 image this loader cannot bind" call for
         * completely different repairs, and reporting both as CORRUPT sends the
         * reader to re-flash a perfectly good file. */
        *status = (hdr->magic == OWX_MAGIC) ? OW_ERR_UNSUPPORTED : OW_ERR_CORRUPT;
        ow_kprintf("[OWINIT] %s: unusable image (%s)\r\n", name,
                   (hdr->magic == OWX_MAGIC) ? "OWX1 form this loader cannot bind"
                                             : "not an OWX1 image");
        return;
    }

    /* Structurally fine.  The remaining question is whether the bytes are the
     * bytes the packer wrote, and the packer is the only party that knows: a
     * scrambled payload passes every structural check in the loader and then
     * faults at CPL3 on the instruction it was corrupted in.  OW_ERR_CORRUPT is
     * right here, unlike the verdict above, because these really are the good
     * bytes in the wrong order or the wrong values. */
    if (!OwOwxImageIsUsable(g_owprobe_pool, len)) {
        *status = OW_ERR_CORRUPT;
        ow_kprintf("[OWINIT] %s: %u byte(s) FAILED CRC32c verification\r\n",
                   name, (unsigned)len);
        return;
    }

    *valid = true;
    *status = OW_SUCCESS;
    ow_kprintf("[OWINIT] %s: %u byte(s), entry 0x%llX, verified\r\n", name,
               (unsigned)len, (unsigned long long)hdr->entry_point);
}

static void owdisk_probe_image_candidates(const char* const* names, uint32_t count,
                                           bool (*seed)(void), bool* seeded,
                                           bool* present, bool* valid,
                                           OW_STATUS* status) {
    uint32_t i;
    for (i = 0; i < count; i++) {
        bool p = false, v = false;
        bool dummy_seeded = true; /* no re-seed for alternate paths */
        OW_STATUS st = OW_ERR_NOT_FOUND;
        owdisk_probe_image(names[i], (i == 0) ? seed : (bool (*)(void))0,
                           (i == 0) ? seeded : &dummy_seeded,
                           &p, &v, &st);
        if (p) {
            /* Keep first present image's status; prefer a valid one. */
            if (!*present || (v && !*valid)) {
                *present = p; *valid = v; *status = st;
            }
            if (v) return;
        }
    }
}

void OwDiskProbeUserspace(OW_USERSPACE_PROBE* out) {
    static const char* k_primary[] = { "F:/OpenWindows/Init/owinit.owx", "/OpenWindows/Init/owinit.owx", OW_INIT_EXEC_NAME };
    static const char* k_emerg[]   = { "F:/OpenWindows/Init/Emergency/owinitv.owx", "/OpenWindows/Init/Emergency/owinitv.owx", OW_INITV_EXEC_NAME };
    static const char* k_rescue[]  = { "F:/OpenWindows/Init/Emergency/owrs.owx", "/OpenWindows/Init/Emergency/owrs.owx", OW_RESCUE_EXEC_NAME };
    if (!out) return;
    out->PrimaryPresent = false;   out->PrimaryValid = false;
    out->PrimaryStatus = OW_ERR_NOT_FOUND;
    out->EmergencyPresent = false; out->EmergencyValid = false;
    out->EmergencyStatus = OW_ERR_NOT_FOUND;
    out->RescuePresent = false;    out->RescueValid = false;
    out->RescueStatus = OW_ERR_NOT_FOUND;

    owdisk_probe_image_candidates(k_primary, 3u, OwDiskSeedTestOwinit,  &g_seeded_owinit,
                                  &out->PrimaryPresent, &out->PrimaryValid,
                                  &out->PrimaryStatus);
    owdisk_probe_image_candidates(k_emerg, 3u, OwDiskSeedTestOwinitv, &g_seeded_owinitv,
                                  &out->EmergencyPresent, &out->EmergencyValid,
                                  &out->EmergencyStatus);
    owdisk_probe_image_candidates(k_rescue, 3u, OwDiskSeedTestOwrs,   &g_seeded_owrs,
                                  &out->RescuePresent, &out->RescueValid,
                                  &out->RescueStatus);

    /* The integrity fixture is seeded here rather than by one of the three image
     * hooks because it belongs to the volume, not to any one image.  Doing it
     * first keeps the failure mode sane: if this fails, the kernel-integrity
     * phase will still halt with a fatal integrity code, but the log will
     * already say why, next to the survey line that has just run. */
    if (!g_seeded_chk) {
        g_seeded_chk = true;
        (void)OwDiskSeedTestChk();
    }
    /* Optional full shell image (OWSH). Not part of emergency boot state. */
    { static bool seeded_owsh = false; if (!seeded_owsh) { seeded_owsh = true; (void)OwDiskSeedTestOwsh(); } }

    /* The crash-dump fixture is seeded last, after the image survey, so that the
     * dump a build carries is written into a volume that is already known to be
     * mounted and whose images have been classified.  Weak default: a build with
     * no crash-dump seeder leaves the volume without one. */
    if (!g_seeded_bdmp) {
        g_seeded_bdmp = true;
        (void)OwDiskSeedTestBdmp();
    }
}

bool OwDiskOwinitPresent(void) {
    OW_USERSPACE_PROBE probe;

    /* A presence test that reports "present" for an image the loader would
     * reject is worse than no presence test at all: the boot would announce a
     * provisioned orchestrator and then fail to enter it.  This reuses the full
     * survey so the answer is the one the hand-off will act on. */
    OwDiskProbeUserspace(&probe);
    return probe.PrimaryValid;
}

OW_STATUS OwDiskInitialize(void) {
    OW_STATUS st;

    st = OwFsOwfsMount();
    if (st == OW_SUCCESS) {
        ow_kprintf("[OWFS] Primary volume mounted (LBA region %u KiB)\r\n",
                   (unsigned int)(OW_RAMDISK_PRIMARY_BLOCKS / 2));
    } else {
        ow_kprintf("[OWFS] Primary mount failed (0x%X)\r\n", (unsigned int)st);
    }

    st = OwFsUsfsMount();
    if (st == OW_SUCCESS) {
        ow_kprintf("[USFS] Secure volume mounted\r\n");
    } else {
        ow_kprintf("[USFS] Secure mount failed (0x%X)\r\n", (unsigned int)st);
    }
    return OW_SUCCESS;
}