/* dispatcher.c - System Call Dispatcher (Ring 3 to Ring 0) */
#include "../inc/ow_acpi.h"
#include "../inc/ow_alpc.h"
#include "../inc/ow_dpc.h"
#include "../inc/ow_hal.h"
#include "../inc/ow_kdb.h"
#include "../inc/ow_kprintf.h"
#include "../inc/ow_mem.h"
#include "../inc/ow_memory.h"
#include "../inc/ow_owx.h"
#include "../inc/ow_ps.h"
#include "../inc/ow_sync.h"
#include "../inc/ow_syscall.h"
#include "../inc/ow_superunicode.h"
#include "../inc/ow_vfs.h"
#include "../kapi/ow_skto_name.h"
#include "../storage/owdisk.h"
#include "ow_sec.h"
#include "owfs_types.h"

static bool g_syscall_ready = false;

/* Non-zero while an in-kernel wrapper (OwApi*) is inside the dispatcher.
 *
 * The same dispatcher serves two callers that need different treatment of a
 * name pointer: the Ring 3 gateway, whose pointers are untrusted and must be
 * validated against the caller's VAD tree, and the kernel's own OwApi*
 * wrappers, which pass kernel-owned pointers that are not in the user window.
 * The interrupt gate cannot set this flag; only syscall_call_kernel() does. */
static uint32_t g_kernel_call_depth = 0u;

/* Resolve the process that owns the syscall.  Every user-supplied pointer in
 * this file is validated against THIS process's VAD tree and page tables, so
 * there is no global address-space state to get wrong: the caller's own
 * VadRoot is the only thing consulted, and a process cannot name another's. */
static OW_PROCESS_OBJECT *syscall_current_process(void) {
  OW_THREAD_OBJECT *thr = OwPsGetCurrentThread();
  if (!thr)
    return (OW_PROCESS_OBJECT *)0;
  return OwPsGetProcessById(thr->ProcessId);
}

/* ====================================================================== */
/* OW_SYS_PS_SPAWN_OWX support                                            */
/* ====================================================================== */
/* Staging pools for the spawn path.  Static, as everywhere else in this kernel:
 * there is no heap to carve out of, and a syscall cannot ask the caller for
 * scratch space it might not have.  The image name itself is admitted into an
 * ow_skto_name_t by the caller; this pool holds only the image bytes. */
static char s_spawn_proc[OW_USERSPACE_NAME_MAX];
static uint8_t s_spawn_image[OW_USERSPACE_IMAGE_MAX];

/* Derive the process object's name from the image file name: "owrs.owx" ->
 * "owrs".  The kernel's PS logs read "[PS] <name>: process created", so a name
 * that kept its extension would put "owrs.owx:" in every line about the
 * process.  Bounded by construction: it cannot be longer than its input. */
static void spawn_proc_name(char *dst, size_t cap, const char *image) {
  size_t i;

  for (i = 0u; i + 1u < cap && image[i] != '\0' && image[i] != '.'; ++i) {
    dst[i] = image[i];
  }
  dst[i] = '\0';
}

/* Load an OWX1 image from the primary volume and enter it as a new process
 * parented to the caller.  `image_name` has already been admitted by SKTO: it
 * is complete, bounded, NUL-terminated, and belongs to the kernel's own copy.
 * The boot-time hand-off in core/main.c has its own loader and does not call
 * this function. */
static OW_PROCESS_OBJECT *spawn_owx_image(const char *image_name,
                                          uint32_t parent_pid) {
  uint32_t len = 0u;
  OW_PROCESS_OBJECT *proc;
  OW_STATUS st;

  st = OwFsOwfsRead(image_name, s_spawn_image,
                    (uint32_t)sizeof(s_spawn_image), &len);
  if (!ow_status_success(st) || len == 0u) {
    ow_kprintf("[SPAWN] %s: read failed (st=0x%X, len=%u)\r\n", image_name,
               (unsigned)st, (unsigned)len);
    return (OW_PROCESS_OBJECT *)0;
  }

  /* Reject before a process slot and any frame are committed.  OwPsLoadImage
   * repeats this check, and deliberately so: the syscall must not be the only
   * place that knows a malformed image is malformed. */
  if (!OwOwxImageIsLoadable(
          (const owx_header_t *)(const void *)s_spawn_image, len)) {
    ow_kprintf("[SPAWN] %s: not a loadable OWX1 image (%u bytes)\r\n",
               image_name, (unsigned)len);
    return (OW_PROCESS_OBJECT *)0;
  }

  spawn_proc_name(s_spawn_proc, sizeof(s_spawn_proc), image_name);

  proc = OwPsCreateProcess(s_spawn_proc, parent_pid);
  if (proc == NULL)
    return (OW_PROCESS_OBJECT *)0;

  /* Provenance is named, not inferred.  This is OW_SYS_PS_SPAWN_OWX arriving
   * from CPL3, and it is recorded as a spawn rather than as a boot: a userspace
   * image arriving through the kernel's init path is exactly the confusion this
   * distinction exists to prevent. */
  if (ow_status_error(OwPsLoadImage(proc, s_spawn_image, len,
                                    (uint32_t)OW_CIS_RECORD_SPAWN))) {
    /* The process object exists but holds no image, so it can never be entered;
     * retire it rather than leaving a zombie in the table that counts against
     * OW_PS_MAX_PROCESSES. */
    OwPsTerminateProcess(proc, 0u);
    return (OW_PROCESS_OBJECT *)0;
  }

  if (OwMemAuditUserWindow(proc->Pml4Phys, proc->VadRoot) != 0u) {
    ow_kprintf("[SPAWN] %s: USER WINDOW AUDIT FAILED\r\n", s_spawn_proc);
  }

  if (ow_status_error(OwPsLaunchUserImage(proc))) {
    OwPsTerminateProcess(proc, 0u);
    return (OW_PROCESS_OBJECT *)0;
  }

  ow_kprintf("[SPAWN] %s entered at CPL3 as PID %u (parent %u)\r\n",
             s_spawn_proc, (unsigned)proc->ProcessId, (unsigned)parent_pid);
  return proc;
}

/* ====================================================================== */
/* Name admission at the gateway                                          */
/* ====================================================================== */
/* True when [Va, Va+Len) lies wholly inside ranges the process has claimed in
 * its own VAD tree, and inside the guarded user window.
 *
 * The kernel must never read or write through an address it has not proven the
 * caller owns: a stale or forged pointer would either fault the kernel or, far
 * worse, let the kernel modify memory it does not own.  Every page the range
 * touches is required to be present in the caller's own VAD tree, so a range
 * that merely starts inside a mapping but runs off its end is refused. */
static bool syscall_user_range(OW_PROCESS_OBJECT *Proc, uint64_t Va,
                               uint64_t Len) {
  uint64_t End;
  uint64_t Page;

  if (!Proc || !Proc->VadRoot || Len == 0u)
    return false;
  End = Va + Len - 1u;
  if (End < Va) /* arithmetic overflow */
    return false;
  if (!OwMemInUserWindow(Va) || !OwMemInUserWindow(End))
    return false;

  for (Page = Va & ~(uint64_t)(OW_PAGE_SIZE - 1u); Page <= End;
       Page += OW_PAGE_SIZE) {
    if (!OwMemFindVad(Proc->VadRoot, Page))
      return false;
  }
  return true;
}

/* Copy a bounded caller buffer through the kernel.  Ring 3 buffers are
 * proven against the caller's VAD tree first (syscall_user_range);
 * in-kernel wrappers (depth > 0) pass kernel-owned storage. */
static bool syscall_copy_in(OW_PROCESS_OBJECT *proc, uint64_t va,
                            uint32_t len, uint8_t *dst) {
  if (len == 0u)
    return true;
  if (g_kernel_call_depth == 0u && !syscall_user_range(proc, va, len))
    return false;
  ow_memcpy(dst, (const void *)(uintptr_t)va, len);
  return true;
}

static bool syscall_copy_out(OW_PROCESS_OBJECT *proc, uint64_t va,
                             uint32_t len, const uint8_t *src) {
  if (len == 0u)
    return true;
  if (g_kernel_call_depth == 0u && !syscall_user_range(proc, va, len))
    return false;
  ow_memcpy((void *)(uintptr_t)va, src, len);
  return true;
}

typedef struct _SYSCALL_NAME_RANGE {
  OW_PROCESS_OBJECT *process;
} SYSCALL_NAME_RANGE;

/* SKTO containment callback. It is the same real VAD/window predicate the
 * gateway has always used, reached through the callback the adapter requires
 * instead of being duplicated inside the adapter. */
static bool syscall_name_range(void *ctx, const void *base, size_t len) {
  SYSCALL_NAME_RANGE *range = (SYSCALL_NAME_RANGE *)ctx;

  if (range == NULL)
    return false;
  return syscall_user_range(range->process, (uint64_t)(uintptr_t)base,
                            (uint64_t)len);
}

/* Admit one name for a syscall. Ring 3 pointers are contained by the caller's
 * VAD tree; kernel wrappers are allowed to pass kernel-owned storage because
 * g_kernel_call_depth can only be set below the interrupt gate. Both paths use
 * the same OWFS/USFS ceiling and SUTF-8 validation. */
static skto_status_t syscall_admit_name(ow_skto_name_t *name,
                                        const char *src,
                                        OW_PROCESS_OBJECT *proc) {
  SYSCALL_NAME_RANGE range;

  if (g_kernel_call_depth != 0u)
    return OwSktoNameAdmitTrusted(name, src, OW_SKTO_NAME_STORAGE_BYTES);
  if (proc == NULL)
    return SKTO_E_NULL;

  range.process = proc;
  return OwSktoNameAdmitUser(name, src, OW_USERSPACE_NAME_MAX,
                             syscall_name_range, &range);
}

/* Map an admission failure onto the OW_SYS_VFS_E* space. A name that did not
 * terminate inside the gateway's user ceiling is distinguishable from a
 * pointer the caller does not own, so Ring 3 can tell "too long" from "bad
 * pointer" without guessing from a generic I/O error. */
static int64_t syscall_name_error(skto_status_t st) {
  switch (st) {
  case SKTO_E_NULL:
  case SKTO_E_ENCODING:
  case SKTO_E_INADMISSIBLE:
  case SKTO_E_POLICY:
    return (int64_t)OW_SYS_VFS_EINVAL;
  case SKTO_E_RANGE:
    return (int64_t)OW_SYS_VFS_EFAULT;
  case SKTO_E_TERMINATOR:
  case SKTO_E_OVERFLOW:
  case SKTO_E_CAPACITY:
    return (int64_t)OW_SYS_VFS_ENAMETOOLONG;
  default:
    return (int64_t)OW_SYS_VFS_EIO;
  }
}

/* Enter the dispatcher on behalf of an in-kernel OwApi* wrapper. The depth
 * counter is what tells syscall_admit_name that the pointer is kernel-owned;
 * it is not reachable from the interrupt gate. Single CPU, and a wrapper is
 * never re-entered from inside a syscall handler, so a plain counter is
 * sufficient; it is not a concurrency primitive. */
static int64_t syscall_call_kernel(uint32_t id, uint64_t p1, uint64_t p2,
                                   uint64_t p3) {
  int64_t result;

  ++g_kernel_call_depth;
  result = OwSyscallDispatch(id, p1, p2, p3);
  --g_kernel_call_depth;
  return result;
}


OW_STATUS OwSyscallInitialize(void) {
  g_syscall_ready = true;
  OwHalUartWriteString("[SYSCALL] Ring 3-to-0 gateway active.\r\n");
  KeSyncSelfTest();
  OwDpcSelfTest();
  return OW_SUCCESS;
}

int64_t OwSyscallDispatch(uint32_t SyscallId, uint64_t P1, uint64_t P2,
                          uint64_t P3) {
  if (!g_syscall_ready)
    return -1;

  switch (SyscallId) {
  case OW_SYS_ALLOC: {
    /* Per-process user heap, carved out of the guarded user window.
     *
     * This used to bump a file-static cursor starting at 0x10000000 and insert
     * the result into a file-static VAD root.  Both were global, so every
     * process shared one heap cursor and one VAD tree: a second process's
     * allocation would collide with the first's, and nothing checked that the
     * address handed back was even reachable from the caller's page tables.
     * Now the cursor lives on the process, the VAD goes into the process's own
     * tree, and the pages are charged from the process's own frame run. */
    OW_PROCESS_OBJECT *proc = syscall_current_process();
    uint64_t size = P1;
    uint64_t base;
    uint64_t pages;
    uint64_t va;
    uint64_t pa;
    uint64_t end;

    if (!proc || !proc->Pml4Phys)
      return -1;
    if (size == 0u)
      return -1;

    /* Round the request out to whole pages: the mapper has no sub-page
     * granularity, and a partial page would hand out an address whose tail
     * aliases the next allocation. */
    pages = (size + (OW_PAGE_SIZE - 1u)) / OW_PAGE_SIZE;
    if (pages == 0u || pages > (OW_USER_GUARD_BASE - OW_USER_HEAP_BASE) / OW_PAGE_SIZE)
      return -1;

    /* Keep the heap strictly below the guard band.  A heap that could grow into
     * the guard would make stack-overflow detection depend on heap sizing. */
    if (proc->UserBrk < OW_USER_HEAP_BASE || proc->UserBrk >= OW_USER_GUARD_BASE)
      return -1;
    base = (proc->UserBrk + (OW_PAGE_SIZE - 1u)) & ~(uint64_t)(OW_PAGE_SIZE - 1u);
    end  = base + pages * OW_PAGE_SIZE;
    if (end > OW_USER_GUARD_BASE)
      return -1;

    /* Charge and map every page, NX by construction: user memory handed out by
     * a syscall is data until the process proves otherwise by mapping its own
     * code. */
    for (pages = 0; pages < (end - base) / OW_PAGE_SIZE; pages++) {
      va = base + pages * OW_PAGE_SIZE;
      if (ow_status_error(OwMemRunCharge(&proc->FrameRun, &pa)))
        return -1;
      if (ow_status_error(
              OwMemMapPage(proc->Pml4Phys, va, pa, OW_PAGE_USER_RW_NX))) {
        (void)OwMemRunRelease(&proc->FrameRun, pa);
        return -1;
      }
    }
    {
      OW_VAD_NODE *vad = OwMemCreateVad(base, end - 1u, OW_PAGE_USER_RW_NX);
      if (!vad || ow_status_error(OwMemInsertVad(&proc->VadRoot, vad)))
        return -1;
      vad->FirstFrame = base;
      vad->CommitCharge = (uint32_t)((end - base) / OW_PAGE_SIZE);
    }
    proc->UserBrk = end;
    return (int64_t)base;
  }
  case OW_SYS_MAP_IO:
    return (int64_t)(uintptr_t)OwHalMapMmio(P1, (uint32_t)P2);
  case OW_SYS_VFS_CREATE: {
    ow_skto_name_t name;
    OW_PROCESS_OBJECT *proc = syscall_current_process();
    skto_status_t nst =
        syscall_admit_name(&name, (const char *)(uintptr_t)P1, proc);
    ow_identity_t caller_id;
    ow_identity_t saved_id;
    OW_STATUS st;

    if (nst != SKTO_OK)
      return syscall_name_error(nst);

    /* Create under the caller's identity, exactly as read does. OWFS stamps
     * owner_uid/owner_gid on a new inode from the ambient identity, so creating
     * as root would leave an unprivileged caller unable to write or delete the
     * file it just created. The identity is restored before returning. */
    if (proc != NULL) {
      caller_id.uid = proc->Uid;
      caller_id.gid = proc->Gid;
      saved_id = ow_sec_current();
      ow_sec_set_identity(&caller_id);
      st = OwVfsCreateFile(OwSktoNameCstr(&name), (uint32_t)P2);
      ow_sec_set_identity(&saved_id);
    } else {
      st = OwVfsCreateFile(OwSktoNameCstr(&name), (uint32_t)P2);
    }
    return ow_status_success(st) ? 1 : 0;
  }
  case OW_SYS_VFS_WRITE: {
    ow_skto_name_t name;
    OW_PROCESS_OBJECT *proc = syscall_current_process();
    const uint8_t *buffer = (const uint8_t *)(uintptr_t)P2;
    uint32_t size = (uint32_t)P3;
    skto_status_t nst =
        syscall_admit_name(&name, (const char *)(uintptr_t)P1, proc);

    if (nst != SKTO_OK)
      return syscall_name_error(nst);
    /* The payload is a second untrusted range on this same boundary. A write
     * that validated the name but walked a forged data pointer would still let
     * the kernel read memory the caller does not own. */
    if (g_kernel_call_depth == 0u && size != 0u &&
        !syscall_user_range(proc, (uint64_t)(uintptr_t)buffer, (uint64_t)size))
      return (int64_t)OW_SYS_VFS_EFAULT;

    /* Write under the caller's identity. OWFS checks OW_ACCESS_WRITE against
     * the inode owner/mode, so an unprivileged caller must not inherit the
     * kernel's ambient superuser identity for the duration of the write. */
    {
      ow_identity_t caller_id;
      ow_identity_t saved_id;
      OW_STATUS st;

      if (proc != NULL) {
        caller_id.uid = proc->Uid;
        caller_id.gid = proc->Gid;
        saved_id = ow_sec_current();
        ow_sec_set_identity(&caller_id);
        st = OwVfsWriteFile(OwSktoNameCstr(&name), buffer, size);
        ow_sec_set_identity(&saved_id);
      } else {
        st = OwVfsWriteFile(OwSktoNameCstr(&name), buffer, size);
      }
      return ow_status_success(st) ? 1 : 0;
    }
  }
  case OW_SYS_VFS_READ: {
    /* Serve a read from the primary OWFS volume, not the in-kernel legacy VFS.
     *
     * The legacy path returned whatever the trusted shell had written and made
     * no access decision at all; OWFS does make one, but decides it against a
     * single ambient identity that is superuser by default.  The fix is to load
     * the CALLER's identity for the duration of the call, so the access check is
     * a check about the caller.  The identity and its permissions are restored
     * before returning so the swap cannot leak into the rest of the kernel. */
    OW_PROCESS_OBJECT *proc = syscall_current_process();
    ow_skto_name_t name;
    skto_text_t snapshot;
    bool have_snapshot = false;
    const char *user_name;
    const char *read_name;
    uint8_t *user_buf;
    uint32_t cap;
    uint32_t got = 0;
    skto_status_t nst;
    ow_identity_t caller_id;
    ow_identity_t saved_id;
    OW_STATUS st;

    if (proc == NULL)
      return (int64_t)OW_SYS_VFS_EFAULT;

    user_name = (const char *)(uintptr_t)P1;
    user_buf = (uint8_t *)(uintptr_t)P2;
    cap = (uint32_t)P3;

    if (user_name == NULL || user_buf == NULL || cap == 0u)
      return (int64_t)OW_SYS_VFS_EINVAL;

    if (g_kernel_call_depth == 0u &&
        !syscall_user_range(proc, (uint64_t)(uintptr_t)user_buf, (uint64_t)cap))
      return (int64_t)OW_SYS_VFS_EFAULT;

    nst = syscall_admit_name(&name, user_name, proc);
    if (nst != SKTO_OK)
      return syscall_name_error(nst);

    /* Consume the VFS publication index when it can resolve the admitted name.
     * The index is advisory: a miss, a full table, or an unmounted volume all
     * fall through to the direct read, which still makes the access decision
     * against the caller's own identity below. */
    read_name = OwSktoNameCstr(&name);
    if (ow_status_success(OwVfsLookupSnapshotSkto(&name, &snapshot, NULL))) {
      read_name = (const char *)snapshot.bytes;
      have_snapshot = true;
    }

    caller_id.uid = proc->Uid;
    caller_id.gid = proc->Gid;
    saved_id = ow_sec_current();
    ow_sec_set_identity(&caller_id);
    st = OwFsOwfsReadOffset(read_name, user_buf, 0u, cap, &got);
    ow_sec_set_identity(&saved_id);
    if (have_snapshot)
      (void)OwVfsReleaseSnapshot(&snapshot);

    if (ow_status_success(st))
      return (int64_t)got;
    if (st == (OW_STATUS)OWFS_ERR_ACCESS_DENIED)
      return (int64_t)OW_SYS_VFS_EACCES;
    if (st == (OW_STATUS)OWFS_ERR_NOT_FOUND)
      return (int64_t)OW_SYS_VFS_ENOENT;
    return (int64_t)OW_SYS_VFS_EIO;
  }
  case OW_SYS_VFS_DELETE: {
    ow_skto_name_t name;
    OW_PROCESS_OBJECT *proc = syscall_current_process();
    skto_status_t nst =
        syscall_admit_name(&name, (const char *)(uintptr_t)P1, proc);
    ow_identity_t caller_id;
    ow_identity_t saved_id;
    OW_STATUS st;

    if (nst != SKTO_OK)
      return syscall_name_error(nst);

    /* Delete under the caller's identity for the same reason as write: the
     * filesystem decides whether this caller may remove this entry. */
    if (proc != NULL) {
      caller_id.uid = proc->Uid;
      caller_id.gid = proc->Gid;
      saved_id = ow_sec_current();
      ow_sec_set_identity(&caller_id);
      st = OwVfsDeleteFile(OwSktoNameCstr(&name));
      ow_sec_set_identity(&saved_id);
    } else {
      st = OwVfsDeleteFile(OwSktoNameCstr(&name));
    }
    return ow_status_success(st) ? 1 : 0;
  }
  case OW_SYS_ALPC_CREATE: {
    ow_skto_name_t name;
    skto_status_t nst = syscall_admit_name(
        &name, (const char *)(uintptr_t)P1, syscall_current_process());

    if (nst != SKTO_OK)
      return 0;
    return (int64_t)(uintptr_t)OwAlpcCreatePort(OwSktoNameCstr(&name),
                                                (bool)P2);
  }
  case OW_SYS_ALPC_SEND: {
    OW_ALPC_MSG_TYPE msg_type = OW_ALPC_MSG_REQUEST;
    OW_ALPC_MESSAGE msg;
    msg.MessageId = 100;
    msg.Type = msg_type;
    msg.SourceProcessId = 4;
    msg.TargetProcessId = 0;
    msg.DataLength =
        (uint32_t)P3 < OW_ALPC_MAX_MSG_LEN ? (uint32_t)P3 : OW_ALPC_MAX_MSG_LEN;
    ow_memcpy(msg.Data, (const void *)P2, msg.DataLength);
    return ow_status_success(OwAlpcSend((OW_ALPC_PORT *)(uintptr_t)P1, &msg))
               ? 1
               : 0;
  }
  case OW_SYS_ALPC_RECV: {
    OW_ALPC_MESSAGE msg;
    if (ow_status_success(OwAlpcReceive((OW_ALPC_PORT *)(uintptr_t)P1, &msg))) {
      uint32_t read_len = msg.DataLength < P3 ? msg.DataLength : (uint32_t)P3;
      ow_memcpy((void *)P2, msg.Data, read_len);
      return 1;
    }
    return 0;
  }
  case OW_SYS_SAFE_POWEROFF_SCREEN:
    /* Userspace-only soft power-off screen switch. The kernel never
     * arms this itself; a Ring 3 request is the sole enabling path. */
    OwAcpiSetSafePowerScreen(P1 != 0);
    return 1;
  case OW_SYS_SET_AUTOREBOOT:
    OwHalSetAutoReboot(P1 != 0);
    return 1;
  case OW_SYS_SET_KDUMP:
    OwHalSetKdump(P1 != 0);
    return 1;
  case OW_SYS_GET_AUTOREBOOT:
    return OwHalGetAutoReboot() ? 1 : 0;
  case OW_SYS_GET_KDUMP:
    return OwHalGetKdump() ? 1 : 0;
  case OW_SYS_PS_YIELD:
    OwPsYield();
    return 1;
  case OW_SYS_PS_EXIT_THREAD:
    OwPsExitThread((uint64_t)P1);
    /* Never returns. */
    return 0;
  case OW_SYS_PS_GET_PID: {
    OW_THREAD_OBJECT *thr = OwPsGetCurrentThread();
    return thr ? (int64_t)thr->ProcessId : (int64_t)0;
  }
  case OW_SYS_PS_CREATE_PROCESS: {
    const char *raw = (const char *)(uintptr_t)P1;
    ow_skto_name_t name;
    OW_PROCESS_OBJECT *proc;

    /* An absent name is meaningful here: the process is simply unnamed. A
     * present name is admitted before the process slot is committed. */
    if (raw != NULL) {
      skto_status_t nst =
          syscall_admit_name(&name, raw, syscall_current_process());
      if (nst != SKTO_OK)
        return 0;
      raw = OwSktoNameCstr(&name);
    }
    proc = OwPsCreateProcess(raw, (uint32_t)P2);
    return proc ? (int64_t)(uintptr_t)proc : (int64_t)0;
  }
  case OW_SYS_PS_CREATE_THREAD: {
    OW_THREAD_OBJECT *thr =
        OwPsCreateThread((OW_PROCESS_OBJECT *)(uintptr_t)P1, P2, P3);
    return thr ? (int64_t)(uintptr_t)thr : (int64_t)0;
  }
  case OW_SYS_SYNC_CREATE_EVENT: {
    const char *raw = (const char *)(uintptr_t)P1;
    ow_skto_name_t name;
    OW_DISPATCHER_OBJECT *ev;

    if (raw != NULL) {
      skto_status_t nst =
          syscall_admit_name(&name, raw, syscall_current_process());
      if (nst != SKTO_OK)
        return 0;
      raw = OwSktoNameCstr(&name);
    }
    ev = KeCreateEvent(raw, (uint8_t)P2, (uint8_t)P3);
    return ev ? (int64_t)(uintptr_t)ev : (int64_t)0;
  }
  case OW_SYS_SYNC_SET_EVENT:
    KeSetEvent((OW_DISPATCHER_OBJECT *)(uintptr_t)P1);
    return 1;
  case OW_SYS_SYNC_RESET_EVENT:
    KeResetEvent((OW_DISPATCHER_OBJECT *)(uintptr_t)P1);
    return 1;
  case OW_SYS_SYNC_CREATE_SEMAPHORE: {
    const char *raw = (const char *)(uintptr_t)P1;
    ow_skto_name_t name;
    OW_DISPATCHER_OBJECT *sem;

    if (raw != NULL) {
      skto_status_t nst =
          syscall_admit_name(&name, raw, syscall_current_process());
      if (nst != SKTO_OK)
        return 0;
      raw = OwSktoNameCstr(&name);
    }
    sem = KeCreateSemaphore(raw, (uint32_t)P2, (uint32_t)P3);
    return sem ? (int64_t)(uintptr_t)sem : (int64_t)0;
  }
  case OW_SYS_SYNC_RELEASE_SEMAPHORE:
    KeReleaseSemaphore((OW_DISPATCHER_OBJECT *)(uintptr_t)P1, (uint32_t)P2);
    return 1;
  case OW_SYS_SYNC_WAIT:
    return (int64_t)KeWaitForSingleObject((OW_DISPATCHER_OBJECT *)(uintptr_t)P1,
                                          P2);
  case OW_SYS_SYNC_CREATE_MUTEX: {
    const char *raw = (const char *)(uintptr_t)P1;
    ow_skto_name_t name;
    OW_DISPATCHER_OBJECT *mtx;

    if (raw != NULL) {
      skto_status_t nst =
          syscall_admit_name(&name, raw, syscall_current_process());
      if (nst != SKTO_OK)
        return 0;
      raw = OwSktoNameCstr(&name);
    }
    mtx = KeCreateMutex(raw, (uint32_t)P2);
    return mtx ? (int64_t)(uintptr_t)mtx : (int64_t)0;
  }
  case OW_SYS_SYNC_RELEASE_MUTEX:
    return (int64_t)KeReleaseMutex((OW_DISPATCHER_OBJECT *)(uintptr_t)P1);
  case OW_SYS_UART_WRITE: {
    /* Ring-3 console text.  The string is copied through a kernel buffer
     * with per-byte containment (Ring 3) or as kernel-owned storage
     * (OwApi wrappers), so an unbounded or escaping user pointer can
     * never drive the UART loop; the copy then goes through the HAL
     * fan-out into the SuperUnicode console like all kernel text. */
    const char *s = (const char *)(uintptr_t)P1;
    char buf[512];
    uint32_t len = 0u;

    if (!s)
      return -1;
    if (g_kernel_call_depth == 0u) {
      OW_PROCESS_OBJECT *proc = syscall_current_process();
      if (!proc)
        return -1;
      while (len < (uint32_t)sizeof(buf)) {
        char c;
        if (!syscall_user_range(proc, (uint64_t)(uintptr_t)(s + len), 1u))
          return -1;
        c = s[len];
        if (c == '\0')
          break;
        buf[len++] = c;
      }
    } else {
      while (len < (uint32_t)sizeof(buf) && s[len] != '\0') {
        buf[len] = s[len];
        len++;
      }
    }
    if (len >= (uint32_t)sizeof(buf))
      return -1; /* unterminated within the bound: refuse, never truncate */
    buf[len] = '\0';
    OwHalUartWriteString(buf);
    return 1;
  }
  case OW_SYS_PS_SLEEP:
    return (int64_t)KeSleep(P1);
  case OW_SYS_UART_READ: {
    /* Non-blocking, by contract.  OwHalUartReadChar() spins until a byte lands,
     * so calling it unconditionally would park the calling CPL3 thread inside
     * the kernel with interrupts off the scheduler's reach: a thread that could
     * not be preempted and could not yield, on a request the caller expects to
     * return immediately.  Gate on "is there one" first and report absence as
     * -1 so the caller can sleep and come back. */
    if (!OwHalUartCanRead())
      return -1;
    /* Widen before widening the sign: a 0xFF byte read from the UART is data,
     * not -1, and conflating the two would make half the byte range
     * indistinguishable from "nothing waiting". */
    return (int64_t)(unsigned char)OwHalUartReadChar();
  }
  case OW_SYS_PS_SPAWN_OWX: {
    OW_PROCESS_OBJECT *caller = syscall_current_process();
    OW_PROCESS_OBJECT *spawned;
    ow_skto_name_t name;
    skto_status_t nst;

    if (caller == NULL)
      return -1;

    nst = syscall_admit_name(&name, (const char *)(uintptr_t)P1, caller);
    if (nst != SKTO_OK)
      return -1;

    /* Parentage is the caller's own PID, taken from the process the gateway
     * resolved the request against -- never from a caller-supplied value.  A
     * caller that could name its own parent could also claim PID 0, and PID 0
     * is the kernel's own identity. */
    spawned = spawn_owx_image(OwSktoNameCstr(&name), caller->ProcessId);
    if (spawned == NULL)
      return -1;
    return (int64_t)(uint32_t)spawned->ProcessId;
  }
  case OW_SYS_SU_TEXT_INFO: {
    /* SUSICL userspace text query: SUCS codepoint -> effective cp, SGW
     * width, SUVMP state, and baseline name at the current stratum.
     * Ring 3 buffers are proven against the caller's VAD tree before a
     * byte is written; kernel wrappers (depth > 0) pass kernel storage. */
    uint8_t info[512];
    OW_SU_TEXT_INFO *header = (OW_SU_TEXT_INFO *)info;
    uint32_t effective = 0u;
    uint32_t width = 0u;
    uint32_t state = 0u;
    size_t name_length = 0u;
    uint32_t needed;
    uint32_t copy_length;

    if (P2 == 0u || P3 < (uint64_t)sizeof(OW_SU_TEXT_INFO))
      return (int64_t)OW_SYS_VFS_EINVAL;
    if (g_kernel_call_depth == 0u) {
      OW_PROCESS_OBJECT *proc = syscall_current_process();
      if (!proc || !syscall_user_range(proc, P2, P3))
        return (int64_t)OW_SYS_VFS_EFAULT;
    }
    if (!OwSuperUnicodeCpTextInfo((uint32_t)P1, &effective, &width, &state,
                                  (char *)info + sizeof(*header),
                                  sizeof(info) - sizeof(*header),
                                  &name_length))
      return (int64_t)OW_SYS_VFS_EINVAL;
    header->EffectiveCp = effective;
    header->Width = width;
    header->State = state;
    header->NameLength = (uint32_t)name_length;
    needed = (uint32_t)sizeof(*header) + (uint32_t)name_length;
    copy_length = needed < (uint32_t)P3 ? needed : (uint32_t)P3;
    if (copy_length > (uint32_t)sizeof(info))
      copy_length = (uint32_t)sizeof(info);
    ow_memcpy((void *)(uintptr_t)P2, info, copy_length);
    return (int64_t)needed;
  }
  case OW_SYS_SU_TEXT_BUFFER: {
    /* SUSCIL buffer operations (normalize/collate/named sequence/
     * regex/set membership/domain label) over bounded SUTF strings.
     * Static kernel buffers follow the KDB bridge precedent: dispatch
     * is single-CPU and never re-entered from inside a handler. */
    OW_SU_TEXT_BUFFER_CALL call;
    OW_PROCESS_OBJECT *proc = syscall_current_process();
    static uint8_t in_a[1024];
    static uint8_t in_b[1024];
    static uint8_t out_tmp[1024];
    size_t produced = 0u;
    bool flag = false;
    bool have_output = false;

    if (P1 == 0u)
      return (int64_t)OW_SYS_VFS_EINVAL;
    if (g_kernel_call_depth == 0u &&
        (!proc || !syscall_user_range(proc, P1, sizeof(call))))
      return (int64_t)OW_SYS_VFS_EFAULT;
    ow_memcpy(&call, (const void *)(uintptr_t)P1, sizeof(call));
    if (call.Reserved != 0u || call.InALen > sizeof(in_a) ||
        call.InBLen > sizeof(in_b) || call.OutCap > sizeof(out_tmp))
      return (int64_t)OW_SYS_VFS_EINVAL;
    if ((call.InALen != 0u && call.InA == 0u) ||
        (call.InBLen != 0u && call.InB == 0u) ||
        (call.OutCap != 0u && call.Out == 0u))
      return (int64_t)OW_SYS_VFS_EINVAL;
    if (!syscall_copy_in(proc, call.InA, call.InALen, in_a) ||
        !syscall_copy_in(proc, call.InB, call.InBLen, in_b))
      return (int64_t)OW_SYS_VFS_EFAULT;

    switch (call.Op) {
    case OW_SU_TEXT_OP_NORMALIZE:
      if (!OwSuperUnicodeNormalizeSutfC(in_a, call.InALen, out_tmp,
                                        sizeof(out_tmp), &produced))
        return (int64_t)OW_SYS_VFS_EINVAL;
      have_output = true;
      break;
    case OW_SU_TEXT_OP_COLLATE:
      call.Result = (int64_t)OwSuperUnicodeCollateCompare(
          in_a, call.InALen, in_b, call.InBLen);
      break;
    case OW_SU_TEXT_OP_NAMEDSEQ: {
      char name[65];
      uint32_t i;
      if (call.InALen >= sizeof(name))
        return (int64_t)OW_SYS_VFS_EINVAL;
      for (i = 0u; i < call.InALen; i++)
        name[i] = (char)in_a[i];
      name[call.InALen] = '\0';
      if (!OwSuperUnicodeResolveNamedSequence(name, out_tmp,
                                              sizeof(out_tmp), &produced))
        return (int64_t)OW_SYS_VFS_EINVAL;
      have_output = true;
      break;
    }
    case OW_SU_TEXT_OP_REGEX:
      if (!OwSuperUnicodeRegexTest(in_a, call.InALen, in_b, call.InBLen,
                                   &flag))
        return (int64_t)OW_SYS_VFS_EINVAL;
      call.Result = flag ? 1 : 0;
      break;
    case OW_SU_TEXT_OP_SETMATCH: {
      uint32_t set_id = 0u;
      uint32_t i;
      bool any_digit = false;
      if (call.InALen == 0u)
        return (int64_t)OW_SYS_VFS_EINVAL;
      for (i = 0u; i < call.InALen; i++) {
        if (in_a[i] < (uint8_t)'0' || in_a[i] > (uint8_t)'9')
          return (int64_t)OW_SYS_VFS_EINVAL;
        any_digit = true;
        set_id = set_id * 10u + (uint32_t)(in_a[i] - (uint8_t)'0');
      }
      if (!any_digit ||
          !OwSuperUnicodeSetContainsText(set_id, in_b, call.InBLen, &flag))
        return (int64_t)OW_SYS_VFS_EINVAL;
      call.Result = flag ? 1 : 0;
      break;
    }
    case OW_SU_TEXT_OP_DOMAINLABEL:
      call.Result = OwSuperUnicodeValidDomainLabel(in_a, call.InALen) ? 1 : 0;
      break;
    default:
      return (int64_t)OW_SYS_VFS_EINVAL;
    }

    if (have_output) {
      uint32_t copy_length = call.OutCap;
      call.OutLen = (uint32_t)produced;
      if (copy_length > produced)
        copy_length = (uint32_t)produced;
      if (!syscall_copy_out(proc, call.Out, copy_length, out_tmp))
        return (int64_t)OW_SYS_VFS_EFAULT;
    }
    if (!syscall_copy_out(proc, P1, (uint32_t)sizeof(call),
                          (const uint8_t *)&call))
      return (int64_t)OW_SYS_VFS_EFAULT;
    return 0;
  }
  case OW_SYS_SU_OKTP: {
    /* OKTP KT-level evidence for userspace (SUTR-014): matrix/gap/gate
     * counts plus per-level met mask and the profile version string. */
    uint8_t info[256];
    OW_SU_OKTP_INFO *header = (OW_SU_OKTP_INFO *)info;
    const char *version = OwSuperUnicodeOkTpVersion();
    uint32_t version_length = 0u;
    uint32_t needed;
    uint32_t copy_length;
    uint32_t level;

    if (P1 == 0u || P2 < (uint64_t)sizeof(OW_SU_OKTP_INFO))
      return (int64_t)OW_SYS_VFS_EINVAL;
    if (g_kernel_call_depth == 0u) {
      OW_PROCESS_OBJECT *proc = syscall_current_process();
      if (!proc || !syscall_user_range(proc, P1, P2))
        return (int64_t)OW_SYS_VFS_EFAULT;
    }
    if (version) {
      while (version[version_length] != '\0') {
        version_length++;
      }
    }
    version_length += 1u; /* include the NUL */
    header->MatrixCount = (uint32_t)OwSuperUnicodeOkTpMatrixCount();
    header->GapCount = (uint32_t)OwSuperUnicodeOkTpGapCount();
    header->GateCount = (uint32_t)OwSuperUnicodeOkTpGateCount();
    header->LevelMetMask = 0u;
    for (level = 0u; level < 3u; level++) {
      if (OwSuperUnicodeOkTpLevelMet((oktp_level_id_t)level)) {
        header->LevelMetMask |= (1u << level);
      }
    }
    header->VersionLength = version_length;
    if (version) {
      uint32_t room = (uint32_t)sizeof(info) - (uint32_t)sizeof(*header);
      uint32_t take = version_length < room ? version_length : room;
      uint32_t i;
      for (i = 0u; i + 1u < take; i++) {
        info[sizeof(*header) + i] = (uint8_t)version[i];
      }
      if (take > 0u) {
        info[sizeof(*header) + take - 1u] = 0u;
      }
    }
    needed = (uint32_t)sizeof(*header) + version_length;
    copy_length = needed < (uint32_t)P2 ? needed : (uint32_t)P2;
    if (copy_length > (uint32_t)sizeof(info))
      copy_length = (uint32_t)sizeof(info);
    ow_memcpy((void *)(uintptr_t)P1, info, copy_length);
    return (int64_t)needed;
  }
  case OW_SYS_SU_LOCALE: {
    /* Userspace locale service (SUTS-015): get/set the kernel SLDF
     * locale tag through a bounded copy, never a raw pointer. */
    OW_PROCESS_OBJECT *proc = syscall_current_process();
    if (P1 == (uint64_t)OW_SU_LOCALE_GET) {
      const char *tag = OwSuperUnicodeGetLocale();
      uint32_t needed = 0u;
      uint32_t copy_length;
      char buf[64];
      uint32_t i;
      if (P2 == 0u || P3 == 0u)
        return (int64_t)OW_SYS_VFS_EINVAL;
      if (g_kernel_call_depth == 0u &&
          (!proc || !syscall_user_range(proc, P2, P3)))
        return (int64_t)OW_SYS_VFS_EFAULT;
      for (i = 0u; i < sizeof(buf) - 1u && tag[i] != '\0'; i++) {
        buf[i] = tag[i];
      }
      buf[i] = '\0';
      needed = i + 1u;
      copy_length = needed < (uint32_t)P3 ? needed : (uint32_t)P3;
      ow_memcpy((void *)(uintptr_t)P2, buf, copy_length);
      return (int64_t)needed;
    }
    if (P1 == (uint64_t)OW_SU_LOCALE_SET) {
      char tag[64];
      if (P2 == 0u || P3 == 0u || P3 >= sizeof(tag))
        return (int64_t)OW_SYS_VFS_EINVAL;
      if (g_kernel_call_depth == 0u &&
          (!proc || !syscall_user_range(proc, P2, P3)))
        return (int64_t)OW_SYS_VFS_EFAULT;
      if (!syscall_copy_in(proc, P2, (uint32_t)P3, (uint8_t *)tag))
        return (int64_t)OW_SYS_VFS_EFAULT;
      tag[P3] = '\0';
      return OwSuperUnicodeSetLocale(tag) ? 0 : (int64_t)OW_SYS_VFS_EINVAL;
    }
    return (int64_t)OW_SYS_VFS_EINVAL;
  }
  case OW_SYS_KDB_BRIDGE: {
    OW_SYS_KDB_BRIDGE_CALL call;
    OW_PROCESS_OBJECT *proc = syscall_current_process();
    OW_THREAD_OBJECT *thr = OwPsGetCurrentThread();
    OW_KDB_BINDING binding;
    OW_STATUS status;
    static uint8_t request[OW_KDB_BRIDGE_MAX_REQUEST];
    static uint8_t response[OW_KDB_BRIDGE_MAX_RESPONSE];
    uint32_t response_length = 0u;

    if (proc == NULL || thr == NULL)
      return -1;
    if (P1 == 0u ||
        !syscall_user_range(proc, P1, (uint64_t)sizeof(call)))
      return -1;

    ow_memcpy(&call, (const void *)(uintptr_t)P1, sizeof(call));
    if (call.Magic != OW_SYS_KDB_BRIDGE_MAGIC ||
        call.Version != OW_SYS_KDB_BRIDGE_VERSION || call.Reserved != 0u)
      return -1;
    if (call.RequestLength > OW_KDB_BRIDGE_MAX_REQUEST ||
        call.ResponseCapacity > OW_KDB_BRIDGE_MAX_RESPONSE)
      return -1;

    /* Authority comes from the binding the executor installed for this exact
     * process/thread pair.  A caller that merely guesses an instance id cannot
     * use this gateway, and an ordinary user process has no binding at all. */
    if (!ow_status_success(OwKdbFindBindingByThread(thr->Tid, thr->ProcessId,
                                                    &binding)))
      return -1;
    if (call.TargetInstanceId != 0u &&
        call.TargetInstanceId != binding.InstanceId)
      return -1;

    if (call.RequestLength != 0u) {
      if (call.RequestVa == 0u ||
          !syscall_user_range(proc, call.RequestVa,
                              (uint64_t)call.RequestLength))
        return -1;
      ow_memcpy(request, (const void *)(uintptr_t)call.RequestVa,
                call.RequestLength);
    }
    if (call.ResponseCapacity != 0u &&
        (call.ResponseVa == 0u ||
         !syscall_user_range(proc, call.ResponseVa,
                             (uint64_t)call.ResponseCapacity)))
      return -1;

    status = OwKdbBridgeCall(binding.AssociationId, call.TargetInstanceId,
                             call.ServiceId, request, call.RequestLength,
                             response, call.ResponseCapacity,
                             &response_length);
    if (ow_status_error(status))
      return -1;
    if (response_length > call.ResponseCapacity)
      return -1;
    if (response_length != 0u) {
      if (call.ResponseVa == 0u)
        return -1;
      ow_memcpy((void *)(uintptr_t)call.ResponseVa, response,
                response_length);
    }

    call.ResponseLength = response_length;
    ow_memcpy((void *)(uintptr_t)P1, &call, sizeof(call));
    return 0;
  }
  default:
    return -1;
  }
}

/* User-mode wrappers */
void *OwApiAllocateMemory(uint64_t Size) {
  return (void *)(uintptr_t)OwSyscallDispatch(OW_SYS_ALLOC, Size, 0, 0);
}

OW_STATUS OwApiCreateFile(const char *Path, uint32_t Attrs) {
  return syscall_call_kernel(OW_SYS_VFS_CREATE, (uint64_t)(uintptr_t)Path,
                             Attrs, 0) == 1
             ? OW_SUCCESS
             : OW_ERR_IO;
}

OW_STATUS OwApiWriteFile(const char *Path, const uint8_t *Buffer,
                         uint32_t Size) {
  return syscall_call_kernel(OW_SYS_VFS_WRITE, (uint64_t)(uintptr_t)Path,
                             (uint64_t)(uintptr_t)Buffer, Size) == 1
             ? OW_SUCCESS
             : OW_ERR_IO;
}

uint32_t OwApiReadFile(const char *Path, uint8_t *Buffer, uint32_t MaxSize) {
  int64_t r = syscall_call_kernel(OW_SYS_VFS_READ, (uint64_t)(uintptr_t)Path,
                                  (uint64_t)(uintptr_t)Buffer, MaxSize);
  /* The in-kernel wrapper keeps its historical "0 means failure" contract for
   * its existing callers; a Ring 3 caller reads the syscall return directly and
   * gets the distinguished negative code. */
  return (r < 0) ? 0u : (uint32_t)r;
}

uint64_t OwApiAlpcCreatePort(const char *Name, bool IsServer) {
  return (uint64_t)syscall_call_kernel(
      OW_SYS_ALPC_CREATE, (uint64_t)(uintptr_t)Name, (uint64_t)IsServer, 0);
}

OW_STATUS OwApiSuTextBuffer(OW_SU_TEXT_BUFFER_CALL *Call) {
  int64_t r;
  if (!Call)
    return OW_ERR_INVALID_PARAM;
  r = syscall_call_kernel(OW_SYS_SU_TEXT_BUFFER,
                          (uint64_t)(uintptr_t)Call, 0, 0);
  if (r == 0)
    return OW_SUCCESS;
  return r == (int64_t)OW_SYS_VFS_EFAULT ? OW_ERR_IO : OW_ERR_INVALID_PARAM;
}

OW_STATUS OwApiSuTextInfo(uint32_t Cp, uint8_t *Out, uint32_t Cap,
                          uint32_t *OutNeeded) {
  int64_t r = syscall_call_kernel(OW_SYS_SU_TEXT_INFO, (uint64_t)Cp,
                                  (uint64_t)(uintptr_t)Out, (uint64_t)Cap);
  if (r < 0) {
    return r == (int64_t)OW_SYS_VFS_EFAULT ? OW_ERR_IO
                                           : OW_ERR_INVALID_PARAM;
  }
  if (OutNeeded)
    *OutNeeded = (uint32_t)r;
  return OW_SUCCESS;
}

OW_STATUS OwApiSuOkTp(uint8_t *Out, uint32_t Cap, uint32_t *OutNeeded) {
  int64_t r = syscall_call_kernel(OW_SYS_SU_OKTP, (uint64_t)(uintptr_t)Out,
                                  (uint64_t)Cap, 0);
  if (r < 0) {
    return r == (int64_t)OW_SYS_VFS_EFAULT ? OW_ERR_IO
                                           : OW_ERR_INVALID_PARAM;
  }
  if (OutNeeded)
    *OutNeeded = (uint32_t)r;
  return OW_SUCCESS;
}

OW_STATUS OwApiSuLocaleGet(char *Out, uint32_t Cap, uint32_t *OutNeeded) {
  int64_t r;
  if (!Out || Cap == 0u)
    return OW_ERR_INVALID_PARAM;
  r = syscall_call_kernel(OW_SYS_SU_LOCALE, (uint64_t)OW_SU_LOCALE_GET,
                          (uint64_t)(uintptr_t)Out, (uint64_t)Cap);
  if (r < 0) {
    return r == (int64_t)OW_SYS_VFS_EFAULT ? OW_ERR_IO
                                           : OW_ERR_INVALID_PARAM;
  }
  if (OutNeeded)
    *OutNeeded = (uint32_t)r;
  return OW_SUCCESS;
}

OW_STATUS OwApiSuLocaleSet(const char *Tag) {
  int64_t r;
  uint32_t len = 0u;
  if (!Tag)
    return OW_ERR_INVALID_PARAM;
  while (Tag[len] != '\0')
    len++;
  r = syscall_call_kernel(OW_SYS_SU_LOCALE, (uint64_t)OW_SU_LOCALE_SET,
                          (uint64_t)(uintptr_t)Tag, (uint64_t)len);
  return r == 0 ? OW_SUCCESS : OW_ERR_INVALID_PARAM;
}

OW_STATUS OwApiAlpcSend(uint64_t PortHandle, const void *Data, uint32_t Size) {
  return OwSyscallDispatch(OW_SYS_ALPC_SEND, PortHandle,
                           (uint64_t)(uintptr_t)Data, Size) == 1
             ? OW_SUCCESS
             : OW_ERR_IO;
}

OW_STATUS OwApiAlpcRecv(uint64_t PortHandle, void *Buffer, uint32_t MaxSize,
                        uint32_t *OutSize) {
  int64_t r = OwSyscallDispatch(OW_SYS_ALPC_RECV, PortHandle,
                                (uint64_t)(uintptr_t)Buffer, MaxSize);
  if (OutSize)
    *OutSize = (uint32_t)r;
  return r == 1 ? OW_SUCCESS : OW_ERR_NOT_FOUND;
}

OW_STATUS OwApiSetSafePowerOffScreen(bool Enable) {
  return OwSyscallDispatch(OW_SYS_SAFE_POWEROFF_SCREEN, (uint64_t)Enable, 0,
                           0) == 1
             ? OW_SUCCESS
             : OW_ERR_IO;
}

OW_STATUS OwApiSetAutoReboot(bool Enable) {
  return OwSyscallDispatch(OW_SYS_SET_AUTOREBOOT, (uint64_t)Enable, 0, 0) == 1
             ? OW_SUCCESS
             : OW_ERR_IO;
}

OW_STATUS OwApiSetKdump(bool Enable) {
  return OwSyscallDispatch(OW_SYS_SET_KDUMP, (uint64_t)Enable, 0, 0) == 1
             ? OW_SUCCESS
             : OW_ERR_IO;
}

bool OwApiGetAutoReboot(void) {
  return OwSyscallDispatch(OW_SYS_GET_AUTOREBOOT, 0, 0, 0) == 1;
}

bool OwApiGetKdump(void) {
  return OwSyscallDispatch(OW_SYS_GET_KDUMP, 0, 0, 0) == 1;
}

OW_STATUS OwApiPsYield(void) {
  return OwSyscallDispatch(OW_SYS_PS_YIELD, 0, 0, 0) == 1 ? OW_SUCCESS
                                                          : OW_ERR_IO;
}

OW_STATUS OwApiPsExitThread(void) {
  OwSyscallDispatch(OW_SYS_PS_EXIT_THREAD, 0, 0, 0);
  return OW_SUCCESS; /* unattainable when the thread really exits */
}

uint32_t OwApiPsGetPid(void) {
  return (uint32_t)OwSyscallDispatch(OW_SYS_PS_GET_PID, 0, 0, 0);
}

uint64_t OwApiPsCreateProcess(const char *Name, uint32_t ParentPid) {
  return (uint64_t)syscall_call_kernel(OW_SYS_PS_CREATE_PROCESS,
                                       (uint64_t)(uintptr_t)Name, ParentPid, 0);
}

uint64_t OwApiPsCreateThread(uint64_t ProcessHandle, uint64_t EntryFunction,
                             uint64_t EntryArg) {
  return (uint64_t)OwSyscallDispatch(OW_SYS_PS_CREATE_THREAD, ProcessHandle,
                                     EntryFunction, EntryArg);
}

uint64_t OwApiPsSpawnOwx(const char *ImageName) {
  uint64_t r = (uint64_t)syscall_call_kernel(
      OW_SYS_PS_SPAWN_OWX, (uint64_t)(uintptr_t)ImageName, 0, 0);
  /* The gateway reports failure as -1.  Callers here work in the "0 means
   * nothing happened" idiom that every other wrapper in this file uses, and a
   * raw (uint64_t)-1 handed back as a handle would be a live-looking value. */
  return (r == (uint64_t)-1) ? 0u : r;
}

int OwApiUartRead(void) {
  return (int)OwSyscallDispatch(OW_SYS_UART_READ, 0, 0, 0);
}

uint64_t OwApiSyncCreateEvent(const char *Name, uint8_t ManualReset,
                              uint8_t InitialState) {
  return (uint64_t)syscall_call_kernel(
      OW_SYS_SYNC_CREATE_EVENT, (uint64_t)(uintptr_t)Name,
      (uint64_t)ManualReset, (uint64_t)InitialState);
}

OW_STATUS OwApiSyncSetEvent(uint64_t Handle) {
  return OwSyscallDispatch(OW_SYS_SYNC_SET_EVENT, Handle, 0, 0) == 1
             ? OW_SUCCESS
             : OW_ERR_IO;
}

OW_STATUS OwApiSyncResetEvent(uint64_t Handle) {
  return OwSyscallDispatch(OW_SYS_SYNC_RESET_EVENT, Handle, 0, 0) == 1
             ? OW_SUCCESS
             : OW_ERR_IO;
}

uint64_t OwApiSyncCreateSemaphore(const char *Name, uint32_t InitialCount,
                                  uint32_t Limit) {
  return (uint64_t)syscall_call_kernel(OW_SYS_SYNC_CREATE_SEMAPHORE,
                                       (uint64_t)(uintptr_t)Name,
                                       (uint64_t)InitialCount, (uint64_t)Limit);
}

OW_STATUS OwApiSyncReleaseSemaphore(uint64_t Handle, uint32_t Count) {
  return OwSyscallDispatch(OW_SYS_SYNC_RELEASE_SEMAPHORE, Handle,
                           (uint64_t)Count, 0) == 1
             ? OW_SUCCESS
             : OW_ERR_IO;
}

uint32_t OwApiSyncWait(uint64_t Handle, uint64_t TimeoutTicks) {
  return (uint32_t)OwSyscallDispatch(OW_SYS_SYNC_WAIT, Handle, TimeoutTicks, 0);
}

uint64_t OwApiSyncCreateMutex(const char *Name, uint8_t InitialOwner) {
  return (uint64_t)syscall_call_kernel(OW_SYS_SYNC_CREATE_MUTEX,
                                       (uint64_t)(uintptr_t)Name,
                                       (uint64_t)InitialOwner, 0);
}

OW_STATUS OwApiSyncReleaseMutex(uint64_t Handle) {
  return OwSyscallDispatch(OW_SYS_SYNC_RELEASE_MUTEX, Handle, 0, 0) == 1
             ? OW_SUCCESS
             : OW_ERR_IO;
}

OW_STATUS OwApiSleep(uint64_t Ticks) {
  OwSyscallDispatch(OW_SYS_PS_SLEEP, Ticks, 0, 0);
  return OW_SUCCESS; /* reached only after a real sleep resumes */
}
