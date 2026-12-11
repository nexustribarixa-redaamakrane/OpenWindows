#include <stdint.h>
#include "ow_types.h"
#include "ow_owx.h"

extern int ow_mmu_map_4k(uint64_t va, int user, int executable, int writable);
extern int ow_mmu_map_4k_in_root(uint64_t root_phys, uint64_t va, int user, int executable, int writable);
extern int ow_mmu_map_page_in_root(uint64_t root_phys, uint64_t va, uint64_t pa, int user, int executable, int writable);
extern uint64_t OwPsGetProcessPageRoot(uint32_t ProcessId);
extern void OwHalUartWriteString(const char *s);
extern void *OwPsGetProcessById(uint32_t Pid);
extern void *OwPsCreateUserThread(void *Proc, uint64_t EntryAddress, uint64_t UserStackTop);
extern void OwPsWakeThread(void *Thr);
extern OW_STATUS OwFsOwfsCreate(const char* name, uint32_t* out_inode);
extern OW_STATUS OwFsOwfsWrite(const char* name, const uint8_t* data, uint32_t len);
extern OW_STATUS OwFsOwfsRead(const char* name, uint8_t* buf, uint32_t bufSize, uint32_t* outRead);
extern void ow_sha256(const uint8_t *data, uint32_t len, uint8_t out[32]);
extern void ow_sha256_to_hex(const uint8_t digest[32], char hex[65]);
extern void ow_kprintf(const char *fmt, ...);

#include "owinit_a64_owx.inc"
#include "owhello_a64_owx.inc"
#include "owinitv_a64_owx.inc"
#include "owrs_a64_owx.inc"
#include "owsh_a64_owx.inc"

#define A64_INIT_NAME "owinit.a64"
#define A64_INIT_OWX_NAME "owinit.owx"
#define A64_INIT_BASE 0x44000000ULL
#define A64_INIT_DATA 0x44001000ULL
#define A64_INIT_STACK_TOP 0x44003000ULL

typedef struct {
    uint8_t  magic[8];   /* "OWA64\0\0\0" */
    uint64_t entry_rva;
    uint64_t image_size;
    uint64_t stack_top;
} OW_A64_INIT_HDR;

static void build_payload(uint8_t *out, uint32_t *out_size) {
    uint32_t *code = (uint32_t *)out;
    uint8_t *data = out;
    static const char msg[] = "A64-EL0: init running\r\n";
    unsigned k = 0;
    unsigned i;
    for (i = 0; i < 256; i++) data[i] = 0;
    for (i = 0; msg[i]; i++) data[0x80 + i] = (uint8_t)msg[i];
    code[k++] = 0xD2800368u;
    code[k++] = 0xD2801000u;
    code[k++] = 0xF2A88000u;
    code[k++] = 0xD28002E1u;
    code[k++] = 0xD4000001u;
    code[k++] = 0xD282000Au;
    code[k++] = 0xF2A8800Au;
    code[k++] = 0xF940014Bu;
    code[k++] = 0x9100056Bu;
    code[k++] = 0xF900014Bu;
    code[k++] = 0x17FFFFFDu;
    *out_size = 256;
}

OW_STATUS ow_aarch64_seed_bringup_chk(void) {
    static const char marker[] = "openwindows-aarch64-bringup";
    uint8_t digest[32]; char hex[65]; char buf[96]; uint32_t n = 0; uint32_t ino = 0; OW_STATUS st;
    ow_sha256((const uint8_t*)marker, (uint32_t)(sizeof(marker)-1), digest);
    ow_sha256_to_hex(digest, hex);
    for (n = 0; n < 64; n++) buf[n] = hex[n];
    buf[n++] = '\r'; buf[n++] = '\n'; buf[n] = 0;
    st = OwFsOwfsCreate("openwinkrnl.chk", &ino);
    if (!ow_status_success(st)) { }
    st = OwFsOwfsWrite("openwinkrnl.chk", (const uint8_t*)buf, n);
    if (ow_status_success(st)) OwHalUartWriteString("[A64-INIT] seeded openwinkrnl.chk\r\n");
    else OwHalUartWriteString("[A64-INIT] seed openwinkrnl.chk FAILED\r\n");
    return st;
}

OW_STATUS ow_aarch64_seed_init_image(void) {
    uint8_t img[512]; OW_A64_INIT_HDR *hdr; uint32_t payload_sz = 0; uint32_t total; uint32_t ino = 0; OW_STATUS st;
    for (total = 0; total < sizeof(img); total++) img[total] = 0;
    hdr = (OW_A64_INIT_HDR *)img;
    hdr->magic[0]='O'; hdr->magic[1]='W'; hdr->magic[2]='A'; hdr->magic[3]='6'; hdr->magic[4]='4';
    hdr->entry_rva = 0;
    hdr->stack_top = A64_INIT_STACK_TOP;
    build_payload(img + sizeof(OW_A64_INIT_HDR), &payload_sz);
    total = (uint32_t)sizeof(OW_A64_INIT_HDR) + payload_sz;
    hdr->image_size = total;
    st = OwFsOwfsCreate(A64_INIT_NAME, &ino);
    if (!ow_status_success(st)) { }
    st = OwFsOwfsWrite(A64_INIT_NAME, img, total);
    if (ow_status_success(st)) OwHalUartWriteString("[A64-INIT] seeded " A64_INIT_NAME "\r\n");
    else OwHalUartWriteString("[A64-INIT] seed " A64_INIT_NAME " FAILED\r\n");
    return st;
}

OW_STATUS ow_aarch64_seed_owx_init(void) {
    uint32_t ino = 0; OW_STATUS st;
    /* Real AArch64 emergency userspace (source-built, dev-signed) into canonical names. */
    st = OwFsOwfsCreate("owinitv.owx", &ino);
    if (!ow_status_success(st)) { }
    st = OwFsOwfsWrite("owinitv.owx", g_owinitv_a64_owx, g_owinitv_a64_owx_size);
    if (ow_status_success(st)) OwHalUartWriteString("[A64-INIT] seeded owinitv.owx (AArch64)\r\n");
    else OwHalUartWriteString("[A64-INIT] seed owinitv.owx FAILED\r\n");
    st = OwFsOwfsCreate("owrs.owx", &ino);
    if (!ow_status_success(st)) { }
    st = OwFsOwfsWrite("owrs.owx", g_owrs_a64_owx, g_owrs_a64_owx_size);
    if (ow_status_success(st)) OwHalUartWriteString("[A64-INIT] seeded owrs.owx (AArch64)\r\n");
    else OwHalUartWriteString("[A64-INIT] seed owrs.owx FAILED\r\n");
    st = OwFsOwfsCreate("owsh.owx", &ino);
    if (!ow_status_success(st)) { }
    st = OwFsOwfsWrite("owsh.owx", g_owsh_a64_owx, g_owsh_a64_owx_size);
    if (ow_status_success(st)) OwHalUartWriteString("[A64-INIT] seeded owsh.owx (AArch64)\r\n");
    else OwHalUartWriteString("[A64-INIT] seed owsh.owx FAILED\r\n");
    /* Optional proof image (not primary init). */
    st = OwFsOwfsCreate("owhello.owx", &ino);
    if (!ow_status_success(st)) { }
    st = OwFsOwfsWrite("owhello.owx", g_owhello_a64_owx, g_owhello_a64_owx_size);
    if (ow_status_success(st)) OwHalUartWriteString("[A64-INIT] seeded owhello.owx (AArch64)\r\n");
    return OW_SUCCESS;
}

extern bool OwOwxValidateHeader(const owx_header_t* H, uint32_t ImageSize);
extern bool OwOwxImageIsLoadable(const owx_header_t* H, uint32_t ImageSize);
extern bool OwPsEnsureProcessFrameRun(uint32_t ProcessId);
extern OW_STATUS OwPsLoadImage(void* Proc, const uint8_t* OwxBuffer, uint32_t OwxSize, uint32_t RecordFlags);
extern void *OwPsCreateProcess(const char* Name, uint32_t ParentPid);
extern uint32_t OwPsProcessGetId(void *Proc);
extern uint64_t OwPsProcessGetEntryPoint(void *Proc);

static int load_aarch64_owx_from_vfs(const char *name) {
    static uint8_t img[16384];
    uint32_t rd = 0; OW_STATUS st; const owx_header_t *h;
    void *kp; void *thr; uint64_t root; uint32_t i; uint64_t max_end = 0; uint64_t stack_base;

    st = OwFsOwfsRead(name, img, sizeof(img), &rd);
    if (!ow_status_success(st) || rd < OWX_HEADER_SIZE) return -20;
    h = (const owx_header_t *)img;
    if (!OwOwxValidateHeader(h, rd)) return -21;
    if (!OwOwxImageIsLoadable(h, rd)) return -22;

    /* Create a real user process for the OWX (not process 0). */
    kp = OwPsCreateProcess("owinit.a64", 0);
    if (!kp) {
        /* Fallback to process 0 only if process creation fails. */
        kp = OwPsGetProcessById(0);
        if (!kp) return -10;
        (void)OwPsEnsureProcessFrameRun(0);
    }
    {
        uint32_t pid = OwPsProcessGetId(kp);
        root = OwPsGetProcessPageRoot(pid);
        if (root == 0) root = OwPsGetProcessPageRoot(0);
    }

    /* Try real OWX loader path first (AArch64-guarded). */
    st = OwPsLoadImage(kp, img, rd, 0x00000001U /* OW_CIS_RECORD_BOOT */);
    if (ow_status_error(st)) {
        ow_kprintf("[A64-INIT] OwPsLoadImage failed st=%u, falling back to bring-up mapper\r\n", (unsigned)st);
        /* Fallback: minimal AArch64 bring-up mapper (real section mapping, no fake success). */
        {
            const owx_section_entry_t *secs = (const owx_section_entry_t *)(const void *)(img + h->section_table_offset);
            for (i = 0; i < h->section_count; i++) {
                const owx_section_entry_t *s = &secs[i];
                uint64_t va; uint64_t end;
                if (s->type == OWX_SECTION_BSS) continue;
                if (s->file_offset + s->size > rd) return -28;
                end = s->virtual_addr + s->size;
                for (va = s->virtual_addr & ~(uint64_t)0xFFFULL; va < end; va += 0x1000ULL) {
                    if (ow_mmu_map_4k_in_root(root, va, 1, (s->type == OWX_SECTION_CODE) ? 1 : 0, 1) != 0) return -29;
                }
                {
                    volatile uint8_t *dst = (volatile uint8_t *)(uintptr_t)s->virtual_addr;
                    const uint8_t *src = img + s->file_offset;
                    uint32_t n; for (n = 0; n < (uint32_t)s->size; n++) dst[n] = src[n];
                }
            }
            for (i = 0; i < h->section_count; i++) {
                const owx_section_entry_t *s = &secs[i];
                uint64_t va; uint64_t end;
                if (s->type != OWX_SECTION_BSS) continue;
                end = s->virtual_addr + s->size;
                for (va = s->virtual_addr & ~(uint64_t)0xFFFULL; va < end; va += 0x1000ULL) {
                    if (ow_mmu_map_4k_in_root(root, va, 1, 0, 1) != 0) return -30;
                }
                {
                    volatile uint8_t *dst = (volatile uint8_t *)(uintptr_t)s->virtual_addr;
                    uint32_t n; for (n = 0; n < (uint32_t)s->size; n++) dst[n] = 0;
                }
            }
        }
    } else {
        OwHalUartWriteString("[A64-INIT] OwPsLoadImage OK\r\n");
    }

    /* Map a small user stack above the highest mapped section. */
    {
        const owx_section_entry_t *secs = (const owx_section_entry_t *)(const void *)(img + h->section_table_offset);
        for (i = 0; i < h->section_count; i++) {
            uint64_t end = secs[i].virtual_addr + secs[i].size;
            if (end > max_end) max_end = end;
        }
    }
    stack_base = (max_end + 0xFFFULL) & ~(uint64_t)0xFFFULL;
    if (stack_base == 0) stack_base = 0x44002000ULL;
    stack_base += 0x1000ULL; /* guard gap */
    if (ow_mmu_map_4k_in_root(root, stack_base, 1, 0, 1) != 0) return -33;
    __asm__ volatile("dsb ish" ::: "memory");
    __asm__ volatile("ic iallu" ::: "memory");
    __asm__ volatile("dsb ish" ::: "memory");
    __asm__ volatile("isb" ::: "memory");

    {
        uint64_t ep = OwPsProcessGetEntryPoint(kp);
        if (ep == 0) ep = h->entry_point;
        thr = OwPsCreateUserThread(kp, ep, stack_base + 0x1000ULL);
    }
    if (!thr) return -11;
    OwPsWakeThread(thr);
    OwHalUartWriteString("[A64-INIT] launched AArch64 OWX from VFS (process)\r\n");
    return 0;
}

static int launch_aarch64_owx_from_vfs(const char *name) {
    return load_aarch64_owx_from_vfs(name);
}

int ow_aarch64_launch_init_from_vfs(void) {
    static uint8_t img[1024];
    uint32_t rd = 0; OW_STATUS st; OW_A64_INIT_HDR *hdr; void *kp; void *thr; uint64_t root; uint32_t i;
    volatile uint8_t *dst; const uint8_t *src;

    /* Prefer real AArch64 OWX init. */
    if (launch_aarch64_owx_from_vfs(A64_INIT_OWX_NAME) == 0) return 0;

    st = OwFsOwfsRead(A64_INIT_NAME, img, sizeof(img), &rd);
    if (!ow_status_success(st) || rd < sizeof(OW_A64_INIT_HDR)) {
        OwHalUartWriteString("[A64-INIT] no AArch64 init image in VFS\r\n");
        return -20;
    }
    hdr = (OW_A64_INIT_HDR *)img;
    if (!(hdr->magic[0]=='O' && hdr->magic[1]=='W' && hdr->magic[2]=='A' && hdr->magic[3]=='6' && hdr->magic[4]=='4')) {
        OwHalUartWriteString("[A64-INIT] bad init image magic\r\n");
        return -21;
    }
    if (hdr->image_size > rd || hdr->image_size > sizeof(img)) return -22;

    kp = OwPsGetProcessById(0);
    if (!kp) { OwHalUartWriteString("[A64-INIT] no kernel process\r\n"); return -10; }
    root = OwPsGetProcessPageRoot(0);

    if (ow_mmu_map_4k_in_root(root, A64_INIT_BASE, 1, 1, 1) != 0) return -30;
    if (ow_mmu_map_4k_in_root(root, A64_INIT_DATA, 1, 0, 1) != 0) return -31;
    if (ow_mmu_map_4k_in_root(root, 0x44002000ULL, 1, 0, 1) != 0) return -32;

    dst = (volatile uint8_t *)(uintptr_t)A64_INIT_BASE;
    src = img + sizeof(OW_A64_INIT_HDR);
    for (i = 0; i < (uint32_t)(hdr->image_size - sizeof(OW_A64_INIT_HDR)); i++) dst[i] = src[i];
    for (i = 0; i < 64; i++) ((volatile uint64_t *)(uintptr_t)A64_INIT_DATA)[i] = 0;
    __asm__ volatile("dsb ish" ::: "memory");
    __asm__ volatile("ic iallu" ::: "memory");
    __asm__ volatile("dsb ish" ::: "memory");
    __asm__ volatile("isb" ::: "memory");

    thr = OwPsCreateUserThread(kp, A64_INIT_BASE + hdr->entry_rva, hdr->stack_top);
    if (!thr) { OwHalUartWriteString("[A64-INIT] create user thread failed\r\n"); return -11; }
    OwPsWakeThread(thr);
    OwHalUartWriteString("[A64-INIT] launched AArch64 init from VFS image\r\n");
    return 0;
}

int ow_aarch64_bringup_launch_init(void) {
    /* Seed native init images if missing, then launch from VFS (OWX preferred). */
    (void)ow_aarch64_seed_init_image();
    (void)ow_aarch64_seed_owx_init();
    return ow_aarch64_launch_init_from_vfs();
}
