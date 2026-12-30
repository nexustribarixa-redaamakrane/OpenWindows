/* shell.c - OpenWindows Debug Shell (Ring 0) */
#include "../inc/ow_acpi.h"
#include "../inc/ow_diag.h"
#include "../inc/ow_ecosys.h"
#include "../inc/ow_hal.h"
#include "../inc/ow_kprintf.h"
#include "../inc/ow_mem.h"
#include "../inc/ow_memory.h"
#include "../inc/ow_ps.h"
#include "../inc/ow_net.h"
#include "../inc/ow_rc.h"
#include "../inc/ow_runlevel.h"
#include "../inc/ow_sentinel.h"
#include "../inc/ow_shell.h"
#include "../inc/ow_string.h"
#include "../inc/ow_syscall.h"
#include "../inc/ow_superunicode.h"
#include "../inc/ow_vfs.h"
#include "../storage/owdisk.h"

static char g_CmdLine[512];

/* Submitted-line history (Up/Down recall, SUAS-003/019): newest last,
 * consecutive duplicates collapsed.  g_HistNav is the recall position
 * (-1 = the line being edited, whose in-progress text is stashed in
 * g_HistStash when recall first steps away from it). */
#define SHELL_HISTORY_MAX 12u
static char g_History[SHELL_HISTORY_MAX][sizeof(g_CmdLine)];
static uint32_t g_HistoryCount;
static int g_HistNav = -1;
static char g_HistStash[sizeof(g_CmdLine)];
static bool g_ShellRunning = false;
static uint32_t g_AutoIdx = 0;

/* Current working directory for the navigation commands (pwd/cd/ls/dir).  The
 * shell is one Ring 0 context, so a single inode and its rendered path are
 * enough; there is no per-process CWD.  Root is OWFS inode 0, set explicitly in
 * OwShellInitialize so the value never depends on zero-initialised BSS
 * coincidentally matching the root inode. */
static uint32_t g_CwdInode = 0;
static char     g_CwdPath[256] = "/";

/* The diagnostics started with the existing test scripts -- help, SUCS mode
 * switches, the UniVIP volume registry, and the OWFS store bring-up -- are now
 * part of the kernel itself: right after boot the shell (as init) runs them
 * automatically. Nothing has to be typed in from outside; the transcript below
 * is produced by the kernel source alone. */
static const char *const k_InitScript[] = {
    "help",
    "status",
    "runlevel",
    "runlevel list",
    "runlevel features",
    "alloc 4096",
    "sucs",
    "sucs ext",
    "sucs",
    "strata status",
    "locale",
    "vip mount 1 131200 kernel",
    "vip resolve 1",
    "vip index /boot/bootvid.owd 12 3",
    "vip lookup /boot/bootvid.owd",
    "vip lookup /nope",
    "vip verify",
    "fs format OWINIT",
    "fs mount",
    "fs mkdir System",
    "fs create bootvid.owd",
    "fs write bootvid.owd OpenWindows storage live",
    "fs read bootvid.owd",
    "fs list",
    "fs status",
    "fs umount",
    "fs mount",
    "fs read bootvid.owd",
    /* Regression cover for the testing report's findings.  Every line below is
     * asserted by tools/qemu_run.ps1, so a regression in any of them fails
     * `make qemu` instead of only turning up in a manual session:
     *   pwd/cd/ls     navigation commands, which did not exist before;
     *   ls <dir>      lists the named directory and reports a missing one,
     *                 instead of silently printing the CWD;
     *   write/read    the VFS facade, now the same on-disk truth as `fs`;
     *   fs read       cross-check that a file written through the VFS facade is
     *                 visible to the OWFS path (the original two-stack
     *                 divergence: `write` and `fs` could not see each other);
     *   sucs commit   applies the mode staged by `sucs ext` with no reboot;
     *   alloc         succeeds for a real size, refuses an oversized one, and
     *                 rejects a near-UINT64_MAX size instead of wrapping the
     *                 page count to zero;
     *   status        reports the managed arena and firmware RAM separately. */
    "pwd",
    "cd System",
    "pwd",
    "ls",
    "ls /",          /* the path argument lists the named dir, not the CWD */
    "cd ..",
    "pwd",
    "ls /nope",      /* a missing path is reported, not silently the CWD */
    "write interop.txt via-vfs-facade",
    "read interop.txt",
    "fs read interop.txt",
    "sucs commit",
    "sucs",
    "alloc 33554432",
    "alloc 18446744073709551615", /* near-UINT64_MAX must not wrap to 0 pages */
    "date",
    "money 1234.5 USD",
    "regex a.c abc",
    "find interop",
    "hostname",
    "link see https://example.com/a on",
    "status"};

static const uint32_t k_InitScriptCount =
    (uint32_t)(sizeof(k_InitScript) / sizeof(k_InitScript[0]));

/* ------------------------------------------------------------------------- */
/* OWsh engine (PowerShell-inspired, no .NET)                                 */
/* Freestanding fixed-capacity: objects, properties, parser, pipeline, vars.   */
/* ------------------------------------------------------------------------- */
#define OWSH_PROP_MAX   8u
#define OWSH_OBJ_MAX    64u
#define OWSH_STAGE_MAX  8u
#define OWSH_TOK_MAX    24u
#define OWSH_VAR_MAX    16u

typedef enum { OWSH_VT_STR = 0, OWSH_VT_INT = 1, OWSH_VT_BOOL = 2 } OwshValType;

typedef struct {
  char name[24];
  char sval[128];
  int64_t ival;
  OwshValType type;
} OwshProp;

typedef struct {
  char type_name[24];
  uint32_t prop_count;
  OwshProp props[OWSH_PROP_MAX];
} OwshObj;

typedef struct {
  OwshObj items[OWSH_OBJ_MAX];
  uint32_t count;
} OwshPipeline;

typedef struct { char name[24]; char value[128]; } OwshVar;

static OwshVar g_OwshVars[OWSH_VAR_MAX];
static uint32_t g_OwshVarCount = 0;
static char g_OwshLastError[128] = "";

static void owsh_set_error(const char *msg) {
  if (!msg) msg = "";
  ow_strncpy(g_OwshLastError, msg, sizeof(g_OwshLastError));
  g_OwshLastError[sizeof(g_OwshLastError)-1] = '\0';
}

static void owsh_var_set(const char *name, const char *value) {
  uint32_t i;
  if (!name || !value) return;
  for (i = 0; i < g_OwshVarCount; i++) {
    if (ow_strcmp(g_OwshVars[i].name, name) == 0) {
      ow_strncpy(g_OwshVars[i].value, value, sizeof(g_OwshVars[i].value));
      g_OwshVars[i].value[sizeof(g_OwshVars[i].value)-1] = '\0';
      return;
    }
  }
  if (g_OwshVarCount < OWSH_VAR_MAX) {
    OwshVar *v = &g_OwshVars[g_OwshVarCount++];
    ow_memset(v, 0, sizeof(*v));
    ow_strncpy(v->name, name, sizeof(v->name)); v->name[sizeof(v->name)-1] = '\0';
    ow_strncpy(v->value, value, sizeof(v->value)); v->value[sizeof(v->value)-1] = '\0';
  }
}
static const char *owsh_var_get(const char *name) {
  uint32_t i;
  if (!name) return (const char *)0;
  for (i = 0; i < g_OwshVarCount; i++) {
    if (ow_strcmp(g_OwshVars[i].name, name) == 0) return g_OwshVars[i].value;
  }
  return (const char *)0;
}

static void owsh_prop_set_str(OwshObj *o, const char *name, const char *value) {
  OwshProp *p;
  if (!o || !name || !value || o->prop_count >= OWSH_PROP_MAX) return;
  p = &o->props[o->prop_count++];
  ow_memset(p, 0, sizeof(*p));
  ow_strncpy(p->name, name, sizeof(p->name)); p->name[sizeof(p->name)-1] = '\0';
  ow_strncpy(p->sval, value, sizeof(p->sval)); p->sval[sizeof(p->sval)-1] = '\0';
  p->type = OWSH_VT_STR; p->ival = 0;
}
static void owsh_prop_set_int(OwshObj *o, const char *name, int64_t num) {
  char buf[32]; uint64_t v; char tmp[32]; int i = 0, j = 0; bool neg = (num < 0);
  OwshProp *p;
  if (!o || !name || o->prop_count >= OWSH_PROP_MAX) return;
  p = &o->props[o->prop_count++];
  ow_memset(p, 0, sizeof(*p));
  ow_strncpy(p->name, name, sizeof(p->name)); p->name[sizeof(p->name)-1] = '\0';
  v = neg ? (uint64_t)(-(num + 1)) + 1u : (uint64_t)num;
  if (v == 0) tmp[i++] = '0';
  while (v > 0 && i < (int)sizeof(tmp)-2) { tmp[i++] = (char)('0' + (v % 10u)); v /= 10u; }
  if (neg) tmp[i++] = '-';
  while (i > 0 && j < (int)sizeof(buf)-1) buf[j++] = tmp[--i];
  buf[j] = '\0';
  ow_strncpy(p->sval, buf, sizeof(p->sval)); p->sval[sizeof(p->sval)-1] = '\0';
  p->type = OWSH_VT_INT; p->ival = num;
}
static void owsh_prop_set_bool(OwshObj *o, const char *name, bool val) {
  OwshProp *p;
  if (!o || !name || o->prop_count >= OWSH_PROP_MAX) return;
  p = &o->props[o->prop_count++];
  ow_memset(p, 0, sizeof(*p));
  ow_strncpy(p->name, name, sizeof(p->name)); p->name[sizeof(p->name)-1] = '\0';
  ow_strncpy(p->sval, val ? "True" : "False", sizeof(p->sval));
  p->type = OWSH_VT_BOOL; p->ival = val ? 1 : 0;
}
static const OwshProp *owsh_prop_get(const OwshObj *o, const char *name) {
  uint32_t i;
  if (!o || !name) return (const OwshProp *)0;
  for (i = 0; i < o->prop_count; i++) {
    if (ow_strcmp(o->props[i].name, name) == 0) return &o->props[i];
  }
  for (i = 0; i < o->prop_count; i++) {
    const char *a = o->props[i].name; const char *b = name; bool eq = true;
    while (*a && *b) { char ca=*a, cb=*b; if (ca>='A'&&ca<='Z') ca=(char)(ca+32); if (cb>='A'&&cb<='Z') cb=(char)(cb+32); if (ca!=cb){eq=false;break;} a++; b++; }
    if (eq && *a=='\0' && *b=='\0') return &o->props[i];
  }
  return (const OwshProp *)0;
}
static void owsh_pipe_init(OwshPipeline *p) { if (p) p->count = 0; }
static OwshObj *owsh_pipe_add(OwshPipeline *p, const char *type_name) {
  OwshObj *o;
  if (!p || p->count >= OWSH_OBJ_MAX) return (OwshObj *)0;
  o = &p->items[p->count++];
  ow_memset(o, 0, sizeof(*o));
  ow_strncpy(o->type_name, type_name ? type_name : "PSObject", sizeof(o->type_name));
  o->type_name[sizeof(o->type_name)-1] = '\0';
  return o;
}
static void owsh_obj_copy(OwshObj *dst, const OwshObj *src) { if (dst && src) *dst = *src; }

static void owsh_render_list(const OwshPipeline *p) {
  uint32_t i, j;
  if (!p || p->count == 0) { ow_kprintf("(empty pipeline)\r\n"); return; }
  for (i = 0; i < p->count; i++) {
    const OwshObj *o = &p->items[i];
    ow_kprintf("\r\nTypeName: %s\r\n", o->type_name);
    for (j = 0; j < o->prop_count; j++) {
      ow_kprintf("  %-16s : %s\r\n", o->props[j].name, o->props[j].sval);
    }
  }
}
static void owsh_render_table(const OwshPipeline *p) {
  uint32_t i, j;
  const OwshObj *first;
  if (!p || p->count == 0) { ow_kprintf("(empty pipeline)\r\n"); return; }
  first = &p->items[0];
  for (j = 0; j < first->prop_count; j++) ow_kprintf("%-18s ", first->props[j].name);
  ow_kprintf("\r\n");
  for (j = 0; j < first->prop_count; j++) ow_kprintf("------------------ ");
  ow_kprintf("\r\n");
  for (i = 0; i < p->count; i++) {
    const OwshObj *o = &p->items[i];
    for (j = 0; j < first->prop_count; j++) {
      const OwshProp *prop = owsh_prop_get(o, first->props[j].name);
      ow_kprintf("%-18s ", prop ? prop->sval : "");
    }
    ow_kprintf("\r\n");
  }
  ow_kprintf("\r\nCount: %u\r\n", (unsigned)p->count);
}

static void owsh_trim(char *s) {
  char *start; char *end; size_t len;
  if (!s) return;
  start = s;
  while (*start == ' ' || *start == '\t') start++;
  end = start + ow_strlen(start);
  while (end > start && (end[-1]==' '||end[-1]=='\t'||end[-1]=='\r'||end[-1]=='\n')) end--;
  len = (size_t)(end-start);
  if (start != s) { size_t k; for (k=0;k<len;k++) s[k]=start[k]; }
  s[len]='\0';
}

static bool owsh_eqi(const char *a, const char *b) {
  char ca, cb; if (!a||!b) return false;
  while (*a && *b) { ca=*a; cb=*b; if (ca>='A'&&ca<='Z') ca=(char)(ca+32); if (cb>='A'&&cb<='Z') cb=(char)(cb+32); if (ca!=cb) return false; a++; b++; }
  return *a=='\0' && *b=='\0';
}

/* Resolve $_ / $_.Prop / $Var to a string. Returns true if resolved. */
static bool owsh_eval_expr(const OwshObj *cur, const char *expr, char *out, size_t out_cap) {
  const char *p = expr;
  const char *val = (const char *)0;
  if (!expr || !out || out_cap == 0) return false;
  out[0] = '\0';
  while (*p == ' ' || *p == '\t') p++;
  if (*p == '"' || *p == '\'') {
    char q = *p++; size_t i=0; while (*p && *p != q && i+1 < out_cap) out[i++] = *p++; out[i]='\0'; return true;
  }
  if (*p == '$') {
    p++;
    if (*p == '_') {
      p++;
      if (*p == '.' && cur) {
        const OwshProp *prop = owsh_prop_get(cur, p+1);
        if (prop) { ow_strncpy(out, prop->sval, out_cap); out[out_cap-1]='\0'; return true; }
      }
      if (cur && cur->prop_count > 0) { ow_strncpy(out, cur->props[0].sval, out_cap); out[out_cap-1]='\0'; return true; }
      ow_strncpy(out, "", out_cap); return true;
    } else {
      char name[64]; size_t i=0;
      while (*p && *p!=' ' && *p!='\t' && *p!='}' && *p!='.' && i+1<sizeof(name)) name[i++]=*p++;
      name[i]='\0';
      if (owsh_eqi(name,"Cwd")||owsh_eqi(name,"PWD")||owsh_eqi(name,"OWPath")) val = g_CwdPath;
      else if (owsh_eqi(name,"ShellName")||owsh_eqi(name,"OWShell")) val = "OWsh";
      else if (owsh_eqi(name,"PSEdition")||owsh_eqi(name,"OWEdition")) val = "OWsh";
      else if (owsh_eqi(name,"true")) val = "True";
      else if (owsh_eqi(name,"false")) val = "False";
      else if (owsh_eqi(name,"null")) val = "";
      else if ((owsh_eqi(name,"PSItem")||owsh_eqi(name,"OWItem")||owsh_eqi(name,"_")) && cur) { if (*p=='.') { const OwshProp *prop=owsh_prop_get(cur,p+1); if(prop){ow_strncpy(out,prop->sval,out_cap); out[out_cap-1]='\0'; return true;} } if (cur->prop_count>0){ow_strncpy(out,cur->props[0].sval,out_cap); out[out_cap-1]='\0'; return true;} ow_strncpy(out,"",out_cap); return true; }
      else val = owsh_var_get(name);
      if (val) { ow_strncpy(out, val, out_cap); out[out_cap-1]='\0'; return true; }
      out[0]='\0'; return true;
    }
  }
  ow_strncpy(out, p, out_cap); out[out_cap-1]='\0';
  return true;
}

static bool owsh_parse_scriptblock(const char *stage, char *body, size_t body_cap) {
  const char *l = stage; const char *r; size_t len;
  if (!body || body_cap==0) return false;
  body[0]='\0';
  while (*l && *l!='{') l++;
  if (*l!='{') return false;
  l++;
  r = l + ow_strlen(l);
  while (r > l && r[-1] != '}') r--;
  if (r > l && r[-1] == '}') r--;
  while (*l==' '||*l=='\t') l++;
  while (r>l && (r[-1]==' '||r[-1]=='\t')) r--;
  len = (size_t)(r-l); if (len >= body_cap) len = body_cap-1;
  ow_memcpy(body, l, len); body[len]='\0';
  return true;
}

/* Simple tokenizer: spaces, single/double quotes, $var expansion. */
static uint32_t owsh_tokenize(const char *line, char tokens[][128], uint32_t max_tok) {
  uint32_t n = 0; const char *p = line;
  if (!line || !tokens) return 0;
  while (*p && n < max_tok) {
    char quote = 0; uint32_t len = 0;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') break;
    if (*p == '"' || *p == '\'') { quote = *p++; }
    while (*p && len < 127) {
      if (quote) { if (*p == quote) { p++; break; } tokens[n][len++] = *p++; }
      else { if (*p == ' ' || *p == '\t' || *p == '|') break; tokens[n][len++] = *p++; }
    }
    tokens[n][len] = '\0';
    if (tokens[n][0] == '$' && tokens[n][1] != '_' ) {
      const char *vn = tokens[n] + 1;
      const char *vv = (const char *)0;
      if (owsh_eqi(vn, "Cwd") || owsh_eqi(vn, "PWD") || owsh_eqi(vn,"OWPath")) vv = g_CwdPath;
      else if (owsh_eqi(vn, "PSEdition") || owsh_eqi(vn,"OWEdition")) vv = "OWsh";
      else if (owsh_eqi(vn, "ShellName") || owsh_eqi(vn,"OWShell")) vv = "OWsh";
      else if (owsh_eqi(vn, "true")) vv = "True";
      else if (owsh_eqi(vn, "false")) vv = "False";
      else if (owsh_eqi(vn, "null")) vv = "";
      else vv = owsh_var_get(vn);
      if (vv) { ow_strncpy(tokens[n], vv, 128); tokens[n][127]='\0'; }
    }
    n++;
    if (!quote && *p == '|') break;
  }
  return n;
}

static uint32_t owsh_split_pipeline(char *line, char *stages[], uint32_t max_stages) {
  uint32_t count = 0; char *p = line; char quote = 0;
  if (!line || !stages || max_stages == 0) return 0;
  stages[count++] = p;
  while (*p && count < max_stages) {
    if (quote) { if (*p == quote) quote = 0; p++; continue; }
    if (*p == '"' || *p == '\'') { quote = *p++; continue; }
    if (*p == '|') { *p = '\0'; stages[count++] = p + 1; }
    p++;
  }
  { uint32_t i; for (i=0;i<count;i++) owsh_trim(stages[i]); }
  return count;
}

static const char *owsh_resolve(const char *cmd) {
  if (!cmd) return "";
  /* Core / discovery */
  if (owsh_eqi(cmd,"Get-Help")||owsh_eqi(cmd,"help")||owsh_eqi(cmd,"?")||owsh_eqi(cmd,"man")) return "Get-Help";
  if (owsh_eqi(cmd,"Get-Status")||owsh_eqi(cmd,"status")) return "Get-Status";
  if (owsh_eqi(cmd,"Get-Location")||owsh_eqi(cmd,"gl")||owsh_eqi(cmd,"pwd")||owsh_eqi(cmd,"cwd")) return "Get-Location";
  if (owsh_eqi(cmd,"Set-Location")||owsh_eqi(cmd,"sl")||owsh_eqi(cmd,"cd")||owsh_eqi(cmd,"chdir")) return "Set-Location";
  if (owsh_eqi(cmd,"Get-ChildItem")||owsh_eqi(cmd,"gci")||owsh_eqi(cmd,"ls")||owsh_eqi(cmd,"dir")) return "Get-ChildItem";
  if (owsh_eqi(cmd,"Get-Content")||owsh_eqi(cmd,"gc")||owsh_eqi(cmd,"cat")||owsh_eqi(cmd,"type")||owsh_eqi(cmd,"read")) return "Get-Content";
  if (owsh_eqi(cmd,"Set-Content")||owsh_eqi(cmd,"sc")||owsh_eqi(cmd,"write")) return "Set-Content";
  if (owsh_eqi(cmd,"Get-Runlevel")||owsh_eqi(cmd,"runlevel")) return "Get-Runlevel";
  if (owsh_eqi(cmd,"Get-Date")||owsh_eqi(cmd,"date")) return "Get-Date";
  if (owsh_eqi(cmd,"Get-Acpi")||owsh_eqi(cmd,"acpi")) return "Get-Acpi";
  if (owsh_eqi(cmd,"Get-Command")||owsh_eqi(cmd,"gcm")) return "Get-Command";
  if (owsh_eqi(cmd,"Get-Variable")||owsh_eqi(cmd,"gv")) return "Get-Variable";
  if (owsh_eqi(cmd,"Set-Variable")||owsh_eqi(cmd,"sv")) return "Set-Variable";
  if (owsh_eqi(cmd,"Get-Member")||owsh_eqi(cmd,"gm")) return "Get-Member";
  if (owsh_eqi(cmd,"Select-Object")||owsh_eqi(cmd,"select")) return "Select-Object";
  if (owsh_eqi(cmd,"Where-Object")||owsh_eqi(cmd,"where")) return "Where-Object";
  if (owsh_eqi(cmd,"ForEach-Object")||owsh_eqi(cmd,"foreach")||owsh_eqi(cmd,"%")) return "ForEach-Object";
  if (owsh_eqi(cmd,"Sort-Object")||owsh_eqi(cmd,"sort")) return "Sort-Object";
  if (owsh_eqi(cmd,"Measure-Object")||owsh_eqi(cmd,"measure")) return "Measure-Object";
  if (owsh_eqi(cmd,"Format-Table")||owsh_eqi(cmd,"ft")) return "Format-Table";
  if (owsh_eqi(cmd,"Format-List")||owsh_eqi(cmd,"fl")) return "Format-List";
  if (owsh_eqi(cmd,"Out-Host")||owsh_eqi(cmd,"oh")) return "Out-Host";
  if (owsh_eqi(cmd,"Out-String")) return "Out-String";
  if (owsh_eqi(cmd,"Write-Output")||owsh_eqi(cmd,"echo")||owsh_eqi(cmd,"print")) return "Write-Output";
  if (owsh_eqi(cmd,"Write-Host")) return "Write-Host";
  if (owsh_eqi(cmd,"Write-Warning")) return "Write-Warning";
  if (owsh_eqi(cmd,"Write-Error")) return "Write-Error";
  if (owsh_eqi(cmd,"Out-Null")) return "Out-Null";
  if (owsh_eqi(cmd,"New-OWObject")||owsh_eqi(cmd,"New-Object")) return "New-OWObject";
  if (owsh_eqi(cmd,"Invoke-Expression")||owsh_eqi(cmd,"iex")) return "Invoke-Expression";
  if (owsh_eqi(cmd,"Clear-Host")||owsh_eqi(cmd,"cls")||owsh_eqi(cmd,"clear")) return "Clear-Host";
  if (owsh_eqi(cmd,"Stop-Computer")||owsh_eqi(cmd,"shutdown")||owsh_eqi(cmd,"poweroff")) return "Stop-Computer";
  if (owsh_eqi(cmd,"Restart-Computer")||owsh_eqi(cmd,"reboot")) return "Restart-Computer";
  if (owsh_eqi(cmd,"Exit-Shell")||owsh_eqi(cmd,"exit")||owsh_eqi(cmd,"quit")) return "Exit-Shell";
  if (owsh_eqi(cmd,"Get-Vip")||owsh_eqi(cmd,"vip")) return "Get-Vip";
  if (owsh_eqi(cmd,"Get-Fs")||owsh_eqi(cmd,"fs")) return "Get-Fs";
  /* Navigation / filesystem */
  if (owsh_eqi(cmd,"Resolve-Path")||owsh_eqi(cmd,"rvpa")) return "Resolve-Path";
  if (owsh_eqi(cmd,"Test-Path")) return "Test-Path";
  if (owsh_eqi(cmd,"Join-Path")) return "Join-Path";
  if (owsh_eqi(cmd,"Split-Path")) return "Split-Path";
  if (owsh_eqi(cmd,"New-Item")||owsh_eqi(cmd,"ni")||owsh_eqi(cmd,"mkdir")||owsh_eqi(cmd,"touch")) return "New-Item";
  if (owsh_eqi(cmd,"Remove-Item")||owsh_eqi(cmd,"ri")||owsh_eqi(cmd,"rm")||owsh_eqi(cmd,"del")) return "Remove-Item";
  if (owsh_eqi(cmd,"Copy-Item")||owsh_eqi(cmd,"cp")) return "Copy-Item";
  if (owsh_eqi(cmd,"Move-Item")||owsh_eqi(cmd,"mv")) return "Move-Item";
  if (owsh_eqi(cmd,"Rename-Item")||owsh_eqi(cmd,"ren")) return "Rename-Item";
  if (owsh_eqi(cmd,"Get-Item")) return "Get-Item";
  if (owsh_eqi(cmd,"Clear-Content")) return "Clear-Content";
  if (owsh_eqi(cmd,"Add-Content")||owsh_eqi(cmd,"ac")) return "Add-Content";
  if (owsh_eqi(cmd,"Out-File")) return "Out-File";
  /* System / process / OS */
  if (owsh_eqi(cmd,"Get-Process")||owsh_eqi(cmd,"gps")||owsh_eqi(cmd,"ps")) return "Get-Process";
  if (owsh_eqi(cmd,"Stop-Process")||owsh_eqi(cmd,"kill")) return "Stop-Process";
  if (owsh_eqi(cmd,"Get-Service")) return "Get-Service";
  if (owsh_eqi(cmd,"Start-Service")) return "Start-Service";
  if (owsh_eqi(cmd,"Stop-Service")) return "Stop-Service";
  if (owsh_eqi(cmd,"Restart-Service")) return "Restart-Service";
  if (owsh_eqi(cmd,"Get-ComputerInfo")||owsh_eqi(cmd,"sysinfo")) return "Get-ComputerInfo";
  if (owsh_eqi(cmd,"Get-Uptime")) return "Get-Uptime";
  if (owsh_eqi(cmd,"Get-TimeZone")) return "Get-TimeZone";
  if (owsh_eqi(cmd,"Get-Random")) return "Get-Random";
  if (owsh_eqi(cmd,"Get-History")||owsh_eqi(cmd,"history")||owsh_eqi(cmd,"h")) return "Get-History";
  if (owsh_eqi(cmd,"Clear-History")) return "Clear-History";
  if (owsh_eqi(cmd,"Get-Alias")||owsh_eqi(cmd,"gal")) return "Get-Alias";
  if (owsh_eqi(cmd,"Set-Alias")||owsh_eqi(cmd,"sal")) return "Set-Alias";
  /* Object / utility */
  if (owsh_eqi(cmd,"Group-Object")||owsh_eqi(cmd,"group")) return "Group-Object";
  if (owsh_eqi(cmd,"Compare-Object")||owsh_eqi(cmd,"compare")||owsh_eqi(cmd,"diff")) return "Compare-Object";
  if (owsh_eqi(cmd,"Tee-Object")||owsh_eqi(cmd,"tee")) return "Tee-Object";
  if (owsh_eqi(cmd,"Select-String")||owsh_eqi(cmd,"sls")||owsh_eqi(cmd,"findstr")) return "Select-String";
  if (owsh_eqi(cmd,"ConvertTo-Json")) return "ConvertTo-Json";
  if (owsh_eqi(cmd,"ConvertFrom-Json")) return "ConvertFrom-Json";
  if (owsh_eqi(cmd,"ConvertTo-Text")) return "ConvertTo-Text";
  if (owsh_eqi(cmd,"Format-Hex")) return "Format-Hex";
  if (owsh_eqi(cmd,"Format-Custom")) return "Format-Custom";
  if (owsh_eqi(cmd,"Out-Default")) return "Out-Default";
  /* String / math */
  if (owsh_eqi(cmd,"Join-String")) return "Join-String";
  if (owsh_eqi(cmd,"Split-String")) return "Split-String";
  if (owsh_eqi(cmd,"Get-Unique")) return "Get-Unique";
  /* Control / diagnostics */
  if (owsh_eqi(cmd,"Test-Connection")||owsh_eqi(cmd,"ping")) return "Test-Connection";
  if (owsh_eqi(cmd,"Start-Sleep")||owsh_eqi(cmd,"sleep")) return "Start-Sleep";
  if (owsh_eqi(cmd,"Wait-Event")) return "Wait-Event";
  if (owsh_eqi(cmd,"Write-Progress")) return "Write-Progress";
  if (owsh_eqi(cmd,"Read-Host")) return "Read-Host";
  if (owsh_eqi(cmd,"Get-Error")) return "Get-Error";
  if (owsh_eqi(cmd,"Invoke-Item")||owsh_eqi(cmd,"ii")) return "Invoke-Item";
  if (owsh_eqi(cmd,"Show-Command")) return "Show-Command";
  /* OWsh-native system */
  if (owsh_eqi(cmd,"Get-OWMemory")||owsh_eqi(cmd,"owmem")) return "Get-OWMemory";
  if (owsh_eqi(cmd,"Get-OWStorage")||owsh_eqi(cmd,"owstor")) return "Get-OWStorage";
  if (owsh_eqi(cmd,"Get-OWNetwork")||owsh_eqi(cmd,"ownet")) return "Get-OWNetwork";
  if (owsh_eqi(cmd,"Get-OWSecurity")||owsh_eqi(cmd,"owsec")) return "Get-OWSecurity";
  if (owsh_eqi(cmd,"Get-OWDriver")||owsh_eqi(cmd,"owdrv")) return "Get-OWDriver";
  if (owsh_eqi(cmd,"Get-OWRunlevel")) return "Get-Runlevel";
  return cmd;
}

static void owsh_emit_get_command(OwshPipeline *out) {
  static const char *names[] = {
    "Get-Help","Get-Command","Get-Alias","Set-Alias","Get-History","Clear-History","Get-Member",
    "Get-Status","Get-ComputerInfo","Get-Uptime","Get-Process","Stop-Process","Get-Service","Start-Service","Stop-Service","Restart-Service",
    "Get-Location","Set-Location","Resolve-Path","Test-Path","Join-Path","Split-Path","Get-Item","Get-ChildItem","New-Item","Remove-Item","Copy-Item","Move-Item","Rename-Item","Get-Content","Set-Content","Add-Content","Clear-Content","Out-File",
    "Select-Object","Where-Object","ForEach-Object","Sort-Object","Measure-Object","Group-Object","Compare-Object","Tee-Object","Select-String",
    "Format-Table","Format-List","Format-Custom","Format-Hex","Out-Host","Out-String","Out-Default","Out-Null",
    "Write-Output","Write-Host","Write-Warning","Write-Error","Write-Progress","Read-Host",
    "Get-Variable","Set-Variable","New-OWObject","ConvertTo-Json","ConvertFrom-Json","ConvertTo-Text","Invoke-Expression","Invoke-Item",
    "Get-Date","Get-TimeZone","Start-Sleep","Wait-Event","Get-Random","Get-Error","Test-Connection",
    "Get-Runlevel","Get-Acpi","Get-Vip","Get-Fs","Get-OWMemory","Get-OWStorage","Get-OWNetwork","Get-OWSecurity","Get-OWDriver",
    "Clear-Host","Stop-Computer","Restart-Computer","Exit-Shell",(const char*)0};
  int i=0; while (names[i]) { OwshObj *o=owsh_pipe_add(out,"OW.CommandInfo"); if(o){owsh_prop_set_str(o,"Name",names[i]); owsh_prop_set_str(o,"Source","OWsh"); owsh_prop_set_str(o,"CommandType","Cmdlet"); owsh_prop_set_str(o,"Version","1.0");} i++; }
}

static void owsh_emit_get_variable(OwshPipeline *out) {
  uint32_t i; OwshObj *o;
  o=owsh_pipe_add(out,"PSVariable"); if(o){owsh_prop_set_str(o,"Name","Cwd"); owsh_prop_set_str(o,"Value",g_CwdPath);} 
  o=owsh_pipe_add(out,"PSVariable"); if(o){owsh_prop_set_str(o,"Name","ShellName"); owsh_prop_set_str(o,"Value","OWsh");}
  o=owsh_pipe_add(out,"PSVariable"); if(o){owsh_prop_set_str(o,"Name","PSEdition"); owsh_prop_set_str(o,"Value","OWsh-Core (no .NET)");}
  for(i=0;i<g_OwshVarCount;i++){ o=owsh_pipe_add(out,"PSVariable"); if(o){owsh_prop_set_str(o,"Name",g_OwshVars[i].name); owsh_prop_set_str(o,"Value",g_OwshVars[i].value);} }
}

static bool owsh_obj_where_match(const OwshObj *o, const char *prop, const char *op, const char *val) {
  const OwshProp *p = owsh_prop_get(o, prop);
  const char *lhs; size_t vl,ll;
  if (!p) return false;
  lhs = p->sval;
  if (!op || owsh_eqi(op,"-eq")||owsh_eqi(op,"eq")||owsh_eqi(op,"==")) return owsh_eqi(lhs,val);
  if (owsh_eqi(op,"-ne")||owsh_eqi(op,"ne")||owsh_eqi(op,"!=")) return !owsh_eqi(lhs,val);
  if (owsh_eqi(op,"-like")||owsh_eqi(op,"like")) {
    vl=ow_strlen(val); ll=ow_strlen(lhs);
    if (vl>0 && val[0]=='*' && val[vl-1]=='*') { char mid[64]; size_t m=vl-2; size_t i2; if(m>=sizeof(mid)) m=sizeof(mid)-1; ow_memcpy(mid,val+1,m); mid[m]='\0';
      for(i2=0;i2+m<=ll;i2++){ size_t k; bool ok=true; for(k=0;k<m;k++){ char a=lhs[i2+k],b=mid[k]; if(a>='A'&&a<='Z')a=(char)(a+32); if(b>='A'&&b<='Z')b=(char)(b+32); if(a!=b){ok=false;break;} } if(ok) return true; } return false; }
    if (vl>0 && val[vl-1]=='*') { size_t m=vl-1,k; for(k=0;k<m && k<ll;k++){ char a=lhs[k],b=val[k]; if(a>='A'&&a<='Z')a=(char)(a+32); if(b>='A'&&b<='Z')b=(char)(b+32); if(a!=b) return false; } return ll>=m; }
    if (vl>0 && val[0]=='*') { size_t m=vl-1,off,k; if(ll<m) return false; off=ll-m; for(k=0;k<m;k++){ char a=lhs[off+k],b=val[1+k]; if(a>='A'&&a<='Z')a=(char)(a+32); if(b>='A'&&b<='Z')b=(char)(b+32); if(a!=b) return false; } return true; }
    return owsh_eqi(lhs,val);
  }
  if (owsh_eqi(op,"-gt")||owsh_eqi(op,"gt")) return p->type==OWSH_VT_INT && p->ival > (int64_t)ow_atoi(val);
  if (owsh_eqi(op,"-lt")||owsh_eqi(op,"lt")) return p->type==OWSH_VT_INT && p->ival < (int64_t)ow_atoi(val);
  if (owsh_eqi(op,"-ge")||owsh_eqi(op,"ge")) return p->type==OWSH_VT_INT && p->ival >= (int64_t)ow_atoi(val);
  if (owsh_eqi(op,"-le")||owsh_eqi(op,"le")) return p->type==OWSH_VT_INT && p->ival <= (int64_t)ow_atoi(val);
  return owsh_eqi(lhs,val);
}


/* Return the raw remainder of the line after a token (spaces intact). */
static char *shell_tail_after(const char *token) {
  const char *end;
  if (!token)
    return (void *)0;
  end = token + ow_strlen(token);
  if (end < &g_CmdLine[sizeof(g_CmdLine) - 1] && *end == '\0')
    end++;
  return (char *)end;
}

/* Echo accepted text bytes.  OwHalUartWriteChar fans out to serial,
 * VGA mirror, and the SCTS plane exactly once (see hal/htl.c). */
static void shell_echo_bytes(const uint8_t *bytes, size_t length) {
  size_t i;
  for (i = 0u; i < length; i++) {
    OwHalUartWriteChar((char)bytes[i]);
  }
  /* The VGA mirror line-buffers for bidi paragraph resolution (see
   * hal/htl.c); editor echo has no trailing newline, so flush here to
   * keep keystrokes visible on the mirror.  The SCTS plane is fed
   * immediately by the UART fan-out regardless. */
  OwHalVgaFlushLine();
}

/* Editor acceptance of one decoded SUCS codepoint at the cursor.  The
 * line buffer holds SUTF bytes (never partial sequences); backspace
 * deletes the preceding STS grapheme cluster; SCP directives and NUL
 * are refused at ingress.  Returns true when the line was submitted. */
static void shell_memmove_bytes(char *dst, const char *src, size_t n) {
  size_t i;
  if (dst < src) {
    for (i = 0u; i < n; i++) {
      dst[i] = src[i];
    }
  } else {
    for (i = n; i > 0u; i--) {
      dst[i - 1u] = src[i - 1u];
    }
  }
}

static size_t shell_width_of(const uint8_t *bytes, size_t length) {
  size_t width = OwSuperUnicodeTextWidth(bytes, length);
  return width == (size_t)-1 ? 1u : width;
}

static void shell_echo_repeat(char c, size_t count) {
  size_t i;
  for (i = 0u; i < count; i++) {
    OwHalUartWriteChar(c);
  }
}

/* Redraw the tail after an in-place edit at the cursor: tail bytes,
 * then erased-width blanks, then back over both. */
static void shell_redraw_tail(uint32_t cursor, uint32_t len,
                              size_t erased_width) {
  size_t tail_width = shell_width_of((const uint8_t *)g_CmdLine + cursor,
                                     len - cursor);
  shell_echo_bytes((const uint8_t *)g_CmdLine + cursor, len - cursor);
  shell_echo_repeat(' ', erased_width);
  shell_echo_repeat('\b', tail_width + erased_width);
}

static bool shell_accept_cp(uint32_t cp, uint32_t *cursor_io,
                            uint32_t *len_io) {
  uint8_t encoded[6];
  size_t encoded_len = 0u;

  if (cp == '\r' || cp == '\n') {
    shell_echo_bytes((const uint8_t *)"\r\n", 2u);
    return true;
  }
  if (cp == 0u || (cp >= 0x00110000u && cp <= 0x0011FFFFu)) {
    return false;
  }
  /* Any accepted edit abandons history recall position (the recalled
   * text becomes the current line's own content from here on). */
  g_HistNav = -1;
  if (cp == 0x08u || cp == 0x7Fu) {
    if (*cursor_io > 0u) {
      size_t cluster = OwSuperUnicodePrevClusterLength(
          (const uint8_t *)g_CmdLine, *cursor_io);
      size_t width;
      if (cluster == 0u || cluster > *cursor_io) {
        cluster = 1u;
      }
      width = shell_width_of((const uint8_t *)g_CmdLine +
                                 (*cursor_io - (uint32_t)cluster),
                             cluster);
      shell_memmove_bytes(g_CmdLine + (*cursor_io - (uint32_t)cluster),
                          g_CmdLine + *cursor_io,
                          *len_io - *cursor_io);
      *cursor_io -= (uint32_t)cluster;
      *len_io -= (uint32_t)cluster;
      g_CmdLine[*len_io] = '\0';
      shell_echo_repeat('\b', width);
      shell_redraw_tail(*cursor_io, *len_io, width);
    }
    return false;
  }
  if (!OwSuperUnicodeEncodeCp(cp, encoded, sizeof(encoded), &encoded_len)) {
    return false;
  }
  if (*len_io + encoded_len < sizeof(g_CmdLine)) {
    size_t i;
    size_t tail_width = shell_width_of((const uint8_t *)g_CmdLine +
                                           *cursor_io,
                                       *len_io - *cursor_io);
    shell_memmove_bytes(g_CmdLine + *cursor_io + encoded_len,
                        g_CmdLine + *cursor_io, *len_io - *cursor_io);
    for (i = 0u; i < encoded_len; i++) {
      g_CmdLine[*cursor_io + (uint32_t)i] = (char)encoded[i];
    }
    *cursor_io += (uint32_t)encoded_len;
    *len_io += (uint32_t)encoded_len;
    g_CmdLine[*len_io] = '\0';
    shell_echo_bytes(encoded, encoded_len);
    if (*cursor_io < *len_io) {
      shell_echo_bytes((const uint8_t *)g_CmdLine + *cursor_io,
                       *len_io - *cursor_io);
      shell_echo_repeat('\b', tail_width);
    }
  }
  return false;
}

typedef enum {
  SHELL_KEY_LEFT,
  SHELL_KEY_RIGHT,
  SHELL_KEY_WORD_LEFT,
  SHELL_KEY_WORD_RIGHT,
  SHELL_KEY_SENTENCE_LEFT,
  SHELL_KEY_SENTENCE_RIGHT,
  SHELL_KEY_HISTORY_PREV,
  SHELL_KEY_HISTORY_NEXT,
  SHELL_KEY_HOME,
  SHELL_KEY_END,
  SHELL_KEY_DELETE
} shell_key_action_t;

static void shell_history_push(const char *line, uint32_t len) {
  uint32_t i;
  if (len == 0u) {
    return;
  }
  if (g_HistoryCount > 0u &&
      ow_strcmp(g_History[g_HistoryCount - 1u], line) == 0) {
    return;
  }
  if (g_HistoryCount == SHELL_HISTORY_MAX) {
    for (i = 1u; i < SHELL_HISTORY_MAX; i++) {
      ow_memcpy(g_History[i - 1u], g_History[i], sizeof(g_CmdLine));
    }
    g_HistoryCount--;
  }
  ow_memcpy(g_History[g_HistoryCount], line, (size_t)len + 1u);
  g_HistoryCount++;
  g_HistNav = -1;
}

/* Up/Down recall: replace the edited line with the adjacent history
 * entry (or the stashed in-progress line past the newest entry),
 * redrawing over the previous display width. */
static void shell_history_recall(int delta, uint32_t *cursor_io,
                                 uint32_t *len_io) {
  const char *target;
  uint32_t target_len;
  size_t old_width;
  size_t new_width;

  if (g_HistoryCount == 0u) {
    return;
  }
  if (delta < 0) {
    if (g_HistNav < 0) {
      ow_memcpy(g_HistStash, g_CmdLine, (size_t)*len_io + 1u);
      g_HistNav = (int)g_HistoryCount - 1;
    } else if (g_HistNav > 0) {
      g_HistNav--;
    } else {
      return;
    }
  } else {
    if (g_HistNav < 0) {
      return;
    }
    g_HistNav++;
    if (g_HistNav >= (int)g_HistoryCount) {
      g_HistNav = -1;
    }
  }
  target = g_HistNav < 0 ? g_HistStash : g_History[g_HistNav];
  target_len = (uint32_t)ow_strlen(target);
  old_width = shell_width_of((const uint8_t *)g_CmdLine, *len_io);
  shell_echo_repeat('\b',
                    shell_width_of((const uint8_t *)g_CmdLine, *cursor_io));
  ow_memcpy(g_CmdLine, target, (size_t)target_len + 1u);
  *len_io = target_len;
  *cursor_io = target_len;
  shell_echo_bytes((const uint8_t *)g_CmdLine, target_len);
  new_width = shell_width_of((const uint8_t *)g_CmdLine, target_len);
  if (old_width > new_width) {
    shell_echo_repeat(' ', old_width - new_width);
    shell_echo_repeat('\b', old_width - new_width);
  }
}

/* Cursor motion/deletion over STS clusters and SUSCIL word segments. */
static void shell_key_action(shell_key_action_t action, uint32_t *cursor_io,
                             uint32_t *len_io) {
  size_t segment;
  size_t width;

  switch (action) {
  case SHELL_KEY_LEFT:
    if (*cursor_io == 0u) {
      return;
    }
    segment = OwSuperUnicodePrevClusterLength((const uint8_t *)g_CmdLine,
                                              *cursor_io);
    if (segment == 0u || segment > *cursor_io) {
      segment = 1u;
    }
    width = shell_width_of((const uint8_t *)g_CmdLine +
                               (*cursor_io - (uint32_t)segment),
                           segment);
    *cursor_io -= (uint32_t)segment;
    shell_echo_repeat('\b', width);
    return;
  case SHELL_KEY_RIGHT:
    if (*cursor_io >= *len_io) {
      return;
    }
    segment = OwSuperUnicodeNextClusterLength(
        (const uint8_t *)g_CmdLine + *cursor_io, *len_io - *cursor_io);
    if (segment == 0u || *cursor_io + segment > *len_io) {
      segment = 1u;
    }
    shell_echo_bytes((const uint8_t *)g_CmdLine + *cursor_io, segment);
    *cursor_io += (uint32_t)segment;
    return;
  case SHELL_KEY_WORD_LEFT:
    if (*cursor_io == 0u) {
      return;
    }
    segment = OwSuperUnicodePrevWordLength((const uint8_t *)g_CmdLine,
                                           *cursor_io);
    if (segment == 0u || segment > *cursor_io) {
      segment = 1u;
    }
    width = shell_width_of((const uint8_t *)g_CmdLine +
                               (*cursor_io - (uint32_t)segment),
                           segment);
    *cursor_io -= (uint32_t)segment;
    shell_echo_repeat('\b', width);
    return;
  case SHELL_KEY_WORD_RIGHT:
    if (*cursor_io >= *len_io) {
      return;
    }
    segment = OwSuperUnicodeNextWordLength(
        (const uint8_t *)g_CmdLine + *cursor_io, *len_io - *cursor_io);
    if (segment == 0u || *cursor_io + segment > *len_io) {
      segment = 1u;
    }
    shell_echo_bytes((const uint8_t *)g_CmdLine + *cursor_io, segment);
    *cursor_io += (uint32_t)segment;
    return;
  case SHELL_KEY_SENTENCE_LEFT:
    if (*cursor_io == 0u) {
      return;
    }
    segment = OwSuperUnicodePrevSentenceLength((const uint8_t *)g_CmdLine,
                                               *cursor_io);
    if (segment == 0u || segment > *cursor_io) {
      segment = 1u;
    }
    width = shell_width_of((const uint8_t *)g_CmdLine +
                               (*cursor_io - (uint32_t)segment),
                           segment);
    *cursor_io -= (uint32_t)segment;
    shell_echo_repeat('\b', width);
    return;
  case SHELL_KEY_SENTENCE_RIGHT:
    if (*cursor_io >= *len_io) {
      return;
    }
    segment = OwSuperUnicodeNextSentenceLength(
        (const uint8_t *)g_CmdLine + *cursor_io, *len_io - *cursor_io);
    if (segment == 0u || *cursor_io + segment > *len_io) {
      segment = 1u;
    }
    shell_echo_bytes((const uint8_t *)g_CmdLine + *cursor_io, segment);
    *cursor_io += (uint32_t)segment;
    return;
  case SHELL_KEY_HISTORY_PREV:
    shell_history_recall(-1, cursor_io, len_io);
    return;
  case SHELL_KEY_HISTORY_NEXT:
    shell_history_recall(1, cursor_io, len_io);
    return;
  case SHELL_KEY_HOME:
    width = shell_width_of((const uint8_t *)g_CmdLine, *cursor_io);
    *cursor_io = 0u;
    shell_echo_repeat('\b', width);
    return;
  case SHELL_KEY_END:
    shell_echo_bytes((const uint8_t *)g_CmdLine + *cursor_io,
                     *len_io - *cursor_io);
    *cursor_io = *len_io;
    return;
  case SHELL_KEY_DELETE:
    if (*cursor_io >= *len_io) {
      return;
    }
    segment = OwSuperUnicodeNextClusterLength(
        (const uint8_t *)g_CmdLine + *cursor_io, *len_io - *cursor_io);
    if (segment == 0u || *cursor_io + segment > *len_io) {
      segment = 1u;
    }
    width = shell_width_of((const uint8_t *)g_CmdLine + *cursor_io, segment);
    shell_memmove_bytes(g_CmdLine + *cursor_io,
                        g_CmdLine + *cursor_io + segment,
                        *len_io - *cursor_io - segment);
    *len_io -= (uint32_t)segment;
    g_CmdLine[*len_io] = '\0';
    shell_redraw_tail(*cursor_io, *len_io, width);
    return;
  }
}

/* Line input is SuperUnicode text end to end: PS/2 keys resolve through
 * STIM (SUAS-019) into SUTF codepoints, UART bytes decode through the
 * SUTF stream decoder, extended/ANSI cursor keys act on the cursor,
 * and edited text is segmented by STS clusters / SUSCIL word breaks.
 * STIM-sourced codepoints are queued to SUTR-015 inside
 * OwSuperUnicodeInputKeyEvent; UART-sourced ones are queued here. */
static void shell_read_line(void) {
  uint32_t cursor = 0;
  uint32_t len = 0;
  bool submitted = false;
  int esc_state = 0; /* 0 ground, 1 after ESC, 2 in CSI params, 3 in CSI modifiers */
  uint32_t esc_param = 0u;

  OwSuperUnicodeDecodeReset();
  g_CmdLine[0] = '\0';
  while (!submitted) {
    if (OwHalUartCanRead()) {
      uint8_t byte = (uint8_t)OwHalUartReadChar();
      uint32_t cp;

      if (esc_state == 1) {
        esc_state = byte == (uint8_t)'[' ? 2 : 0;
        continue;
      }
      if (esc_state == 2 || esc_state == 3) {
        if (byte >= (uint8_t)'0' && byte <= (uint8_t)'9') {
          if (esc_state == 2) {
            esc_param = esc_param * 10u + (uint32_t)(byte - (uint8_t)'0');
          }
          continue;
        }
        if (esc_state == 2 && byte == (uint8_t)';') {
          esc_state = 3;
          continue;
        }
        esc_state = 0;
        if (byte == (uint8_t)'C') {
          shell_key_action(esc_param >= 5u ? SHELL_KEY_WORD_RIGHT
                                           : SHELL_KEY_RIGHT,
                           &cursor, &len);
        } else if (byte == (uint8_t)'D') {
          shell_key_action(esc_param >= 5u ? SHELL_KEY_WORD_LEFT
                                           : SHELL_KEY_LEFT,
                           &cursor, &len);
        } else if (byte == (uint8_t)'A') {
          shell_key_action(esc_param >= 5u ? SHELL_KEY_SENTENCE_LEFT
                                           : SHELL_KEY_HISTORY_PREV,
                           &cursor, &len);
        } else if (byte == (uint8_t)'B') {
          shell_key_action(esc_param >= 5u ? SHELL_KEY_SENTENCE_RIGHT
                                           : SHELL_KEY_HISTORY_NEXT,
                           &cursor, &len);
        } else if (byte == (uint8_t)'H') {
          shell_key_action(SHELL_KEY_HOME, &cursor, &len);
        } else if (byte == (uint8_t)'F') {
          shell_key_action(SHELL_KEY_END, &cursor, &len);
        } else if (byte == (uint8_t)'~') {
          if (esc_param == 3u) {
            shell_key_action(SHELL_KEY_DELETE, &cursor, &len);
          } else if (esc_param == 1u || esc_param == 7u) {
            shell_key_action(SHELL_KEY_HOME, &cursor, &len);
          } else if (esc_param == 4u || esc_param == 8u) {
            shell_key_action(SHELL_KEY_END, &cursor, &len);
          }
        }
        continue;
      }
      if (byte == 0x1Bu) {
        esc_state = 1;
        esc_param = 0u;
        continue;
      }
      if (OwSuperUnicodeDecodeByte(byte, &cp)) {
        (void)OwSuperUnicodeInputPush(cp);
        submitted = shell_accept_cp(cp, &cursor, &len);
      }
      continue;
    }
    if (OwHalKbdCanRead()) {
      OW_KBD_EVENT ev;
      uint8_t out[16];
      size_t out_len = 0u;
      size_t i;

      if (!OwHalKbdReadEvent(&ev)) {
        continue;
      }
      if ((ev.keycode & 0x8000u) != 0u) {
        /* Extended keys are editor actions, not text. */
        if (ev.action != OW_KBD_ACT_RELEASE) {
          uint32_t make = ev.keycode & 0xFFu;
          bool ctrl = (ev.modifiers & OW_KBD_MOD_CTRL) != 0u;
          if (make == 0x4Bu) {
            shell_key_action(ctrl ? SHELL_KEY_WORD_LEFT : SHELL_KEY_LEFT,
                             &cursor, &len);
          } else if (make == 0x4Du) {
            shell_key_action(ctrl ? SHELL_KEY_WORD_RIGHT : SHELL_KEY_RIGHT,
                             &cursor, &len);
          } else if (make == 0x48u) {
            shell_key_action(ctrl ? SHELL_KEY_SENTENCE_LEFT
                                  : SHELL_KEY_HISTORY_PREV,
                             &cursor, &len);
          } else if (make == 0x50u) {
            shell_key_action(ctrl ? SHELL_KEY_SENTENCE_RIGHT
                                  : SHELL_KEY_HISTORY_NEXT,
                             &cursor, &len);
          } else if (make == 0x47u) {
            shell_key_action(SHELL_KEY_HOME, &cursor, &len);
          } else if (make == 0x4Fu) {
            shell_key_action(SHELL_KEY_END, &cursor, &len);
          } else if (make == 0x53u) {
            shell_key_action(SHELL_KEY_DELETE, &cursor, &len);
          }
        }
        continue;
      }
      if (!OwSuperUnicodeInputKeyEvent(ev.keycode, ev.modifiers, ev.action,
                                       out, sizeof(out), &out_len)) {
        continue;
      }
      for (i = 0u; i < out_len && !submitted; i++) {
        uint32_t cp;
        if (OwSuperUnicodeDecodeByte(out[i], &cp)) {
          submitted = shell_accept_cp(cp, &cursor, &len);
        }
      }
      continue;
    }
  }
  g_CmdLine[len] = '\0';
  shell_history_push(g_CmdLine, len);
  if (!OwSuperUnicodeValidateSutf((const uint8_t *)g_CmdLine, len)) {
    ow_kprintf("shell: malformed SUTF command rejected\r\n");
    g_CmdLine[0] = '\0';
  }
}

OW_STATUS OwShellInitialize(void) {
  /* Auto-detect the PS/2 keyboard; UART remains the fallback input. */
  (void)OwHalKbdInitialize();
  g_CwdInode = OwFsOwfsRootInode();
  ow_memcpy(g_CwdPath, "/", 2);
  return OW_SUCCESS;
}

void OwShellPrintBanner(void) {
  ow_kprintf("\r\n");
  ow_kprintf("================================================================="
             "=======\r\n");
  ow_kprintf("  OWsh - OpenWindows Shell (PowerShell-style, Ring 0)\r\n");
  ow_kprintf("  Everything is an object.  Type 'help' for the command list.\r\n");
  ow_kprintf("  PowerShell-style aliases: Get-Help, Get-Status, Get-ChildItem, Set-Location, ...\r\n");
  ow_kprintf("================================================================="
             "=======\r\n");
}

void OwShellPrintHelp(void) {
  ow_kprintf("OWsh commands (PowerShell-style, Verb-Noun). Legacy names also accepted.\r\n");
  ow_kprintf("Pipeline: obj | Where-Object Prop -eq Val | Select-Object P1,P2 | Sort-Object P | Format-Table/List\r\n");
  ow_kprintf("Engine: Get-Command Get-Variable Set-Variable Get-Member ForEach-Object Measure-Object (no .NET)\r\n");
  ow_kprintf("OWsh: Write-Host/Warning/Error Out-Null New-OWObject Invoke-Expression $true/$false/$null $OWItem\r\n");
  ow_kprintf("Language: $x=v; if/elseif/else; while; do{}while(); foreach($i in a,b){...}; switch($v){...}\r\n");
  ow_kprintf("          function Name { ... }; break/continue/return; scriptblocks { $_.Prop } (OWsh-native)\r\n");
  ow_kprintf("\r\n");
  ow_kprintf("  Get-Help                 (help, ?)          Show this command list\r\n");
  ow_kprintf("  Get-Status               (status)           Show system/object state\r\n");
  ow_kprintf("  Get-Runlevel             (runlevel)         Show current runlevel & config\r\n");
  ow_kprintf("  Get-Runlevel list        (runlevel list)    List runlevel profiles (-6..6)\r\n");
  ow_kprintf("  Get-Runlevel features    (runlevel features) Show armed feature set\r\n");
  ow_kprintf("  runlevel set <n>                           Switch runlevel (-6..6)\r\n");
  ow_kprintf("  alloc <size>                               Allocate kernel frame pages (4 KiB)\r\n");
  ow_kprintf("  load <path> <tier>                         Load driver (1/2/3)\r\n");
  ow_kprintf("  Get-Location             (pwd, gl)          Print working directory object\r\n");
  ow_kprintf("  Set-Location <path>      (cd, sl)           Change working directory\r\n");
  ow_kprintf("  Get-ChildItem [dir]      (ls, dir, gci)     List directory entries\r\n");
  ow_kprintf("  Set-Content <name> <txt> (write, sc)        Write file content (VFS)\r\n");
  ow_kprintf("  Get-Content <name>       (read, gc, cat)    Read file content (VFS)\r\n");
  ow_kprintf("  route <hex>                                Query route table\r\n");
  ow_kprintf("  sucs [base|ext|commit]                     Show/stage/apply SUCS mode\r\n");
  ow_kprintf("  oktp                                       Show SuperUnicode OKTP profile\r\n");
  ow_kprintf("  locale [tag]                               Show/set SUSCIL locale (SLDF)\r\n");
  ow_kprintf("  strata <cmd>                               STRATA status|branch|checkout|...\r\n");
  ow_kprintf("  Get-Char <name>          (char)             Resolve named char sequence\r\n");
  ow_kprintf("  Select-String <pat> <txt>(regex)            SUSCIL regex test (SRE)\r\n");
  ow_kprintf("  find <pattern>                             Regex-filtered CWD listing\r\n");
  ow_kprintf("  Get-Date                 (date)             SUSCIL date/time\r\n");
  ow_kprintf("  Format-Money <amt> [ccy] (money)            SUSCIL currency formatting\r\n");
  ow_kprintf("  fold <text>                                Transliteration fold (SUSICL)\r\n");
  ow_kprintf("  Get-Hostname [name]      (hostname)         Show/set SIDN-validated hostname\r\n");
  ow_kprintf("  link <text>                                SULDF link scan\r\n");
  ow_kprintf("  Get-Vip mount|resolve|index|lookup|verify  (vip ...) UniVIP/FVIP ops\r\n");
  ow_kprintf("  Get-Fs format|mount|umount|mkdir|create|write|read|list|status (fs ...)\r\n");
  ow_kprintf("  Invoke-Trap <vector>     (trap)             CPU exception trap (diagnostic)\r\n");
  ow_kprintf("  nuke <hex>                                 Manual KeDropBanHammer\r\n");
  ow_kprintf("  Get-Acpi                 (acpi)             Show ACPI firmware-table status\r\n");
  ow_kprintf("  Clear-Host               (clear, cls)       Clear screen\r\n");
  ow_kprintf("  Stop-Computer            (shutdown)         RC shutdown then ACPI S5 power-off\r\n");
  ow_kprintf("  Restart-Computer         (reboot)           RC shutdown then software reset\r\n");
  ow_kprintf("  Exit-Shell               (exit, quit)       Exit OWsh / shutdown kernel\r\n");
  ow_kprintf("================================================================="
             "=======\r\n\r\n");
}

static void execute_trap(const char *name, uint32_t vector, const char *desc) {
  /* This command exists to *drive* the fatal-fault path on demand so the crash
   * screen, the SMP IPI halt and the halt record can be inspected.  It is a
   * simulation, not evidence that the kernel cannot survive a fault: faults
   * raised by CPL3 code are demand-paged and resumed (see the "[PF] RESOLVED"
   * lines), and this command says so before it halts the shell. */
  ow_kprintf("[TRAP] diagnostic only - injecting Vector %u on purpose to show "
             "the fatal-fault path\r\n", vector);
  ow_kprintf("[TRAP] CPU Hardware Exception Vector %u (%s): %s\r\n", vector,
             name, desc);
  OwHalCrashScreen(name, vector);
  ow_kprintf("\r\nCRITICAL ERROR CODE: U+%08X (%s)\r\n", (unsigned)vector,
             name);
  ow_kprintf("COMPONENT: CPU Interrupt & Trap Gateway\r\n");
  ow_kprintf("REASON: %s\r\n", desc);
  ow_kprintf("STATE DUMP: Registers frozen. SMP cores halted via IPI.\r\n");
  OwHalSmpHaltIPI();
  g_ShellRunning = false;
}

/* Resolve a '/'-separated path against a base directory (or from root when it
 * starts with '/'), walking each component through the OWFS catalog.  The result
 * is written to the caller's out parameters and the shell's current directory is
 * left untouched, so `cd` (which commits the result) and `ls <dir>` (which only
 * reads it) share one resolver.  ".." uses the inode's recorded parent.  Returns
 * false when any component is missing or is not a catalog. */
static bool shell_resolve_path(uint32_t base_inode, const char *base_path,
                               const char *path, uint32_t *out_inode,
                               char *out_path, size_t out_cap) {
  uint32_t inode = base_inode;
  char newpath[sizeof(g_CwdPath)];
  const char *p = path;

  if (!path || *path == '\0' || !out_inode || !out_path || out_cap == 0u)
    return false;

  ow_strncpy(newpath, base_path ? base_path : "/", sizeof(newpath));
  newpath[sizeof(newpath) - 1] = '\0';

  if (*p == '/') {
    inode = OwFsOwfsRootInode();
    ow_strncpy(newpath, "/", sizeof(newpath));
    while (*p == '/')
      p++;
  }

  while (*p) {
    const char *slash = ow_strchr(p, '/');
    size_t len = slash ? (size_t)(slash - p) : ow_strlen(p);
    char comp[128];
    uint32_t next = 0;
    bool is_dir = false;

    if (len == 0) { /* collapse runs of '/' */
      p++;
      continue;
    }
    if (len >= sizeof(comp))
      return false;

    ow_memcpy(comp, p, len);
    comp[len] = '\0';

    if (ow_strcmp(comp, ".") == 0) {
      /* no-op */
    } else if (ow_strcmp(comp, "..") == 0) {
      uint32_t parent = inode;
      if (ow_status_success(OwFsOwfsGetParent(inode, &parent)) &&
          parent != inode) {
        inode = parent;
      } else {
        inode = OwFsOwfsRootInode();
      }
      /* Trim the last component from the rendered path. */
      {
        char *last = newpath + ow_strlen(newpath);
        while (last > newpath && *(last - 1) != '/')
          last--;
        if (last > newpath)
          last--;
        *last = '\0';
        if (newpath[0] == '\0')
          ow_strncpy(newpath, "/", sizeof(newpath));
      }
    } else {
      if (!ow_status_success(OwFsOwfsLookupIn(inode, comp, &next, &is_dir)) ||
          !is_dir)
        return false;
      if (ow_strcmp(newpath, "/") == 0) {
        if (ow_strlen(comp) + 2 > sizeof(newpath))
          return false;
        ow_memcpy(newpath + 1, comp, ow_strlen(comp) + 1);
      } else {
        size_t cur = ow_strlen(newpath);
        size_t n = ow_strlen(comp);
        if (cur + 1 + n + 1 > sizeof(newpath))
          return false;
        newpath[cur] = '/';
        ow_memcpy(newpath + cur + 1, comp, n + 1);
      }
      inode = next;
    }
    p += len;
  }

  ow_strncpy(out_path, newpath, out_cap);
  out_path[out_cap - 1] = '\0';
  *out_inode = inode;
  return true;
}

/* Change the shell's current directory by resolving `path` against it.  Leaves
 * the CWD untouched when the path does not resolve. */
static bool shell_cd_apply(const char *path) {
  uint32_t inode;
  char newpath[sizeof(g_CwdPath)];

  if (!shell_resolve_path(g_CwdInode, g_CwdPath, path, &inode, newpath,
                          sizeof(newpath)))
    return false;

  g_CwdInode = inode;
  ow_strncpy(g_CwdPath, newpath, sizeof(g_CwdPath));
  g_CwdPath[sizeof(g_CwdPath) - 1] = '\0';
  return true;
}

/* Execute one pipeline stage. Returns true if handled. */
static bool owsh_run_pipeline(char *line);
static bool owsh_exec_stage(const char *stage, OwshPipeline *in, OwshPipeline *out, bool is_last) {
  char buf[512];
  char toks[OWSH_TOK_MAX][128];
  uint32_t nt, i;
  const char *cmd;
  if (!stage || !out) return false;
  owsh_pipe_init(out);
  ow_strncpy(buf, stage, sizeof(buf)); buf[sizeof(buf)-1]='\0'; owsh_trim(buf);
  if (buf[0] == '\0') return true;
  nt = owsh_tokenize(buf, toks, OWSH_TOK_MAX);
  if (nt == 0) return true;
  cmd = owsh_resolve(toks[0]);

  if (owsh_eqi(cmd,"Format-Table")) { owsh_render_table(in); return true; }
  if (owsh_eqi(cmd,"Format-List")) { owsh_render_list(in); return true; }
  if (owsh_eqi(cmd,"Out-Host") || owsh_eqi(cmd,"Out-String")) { owsh_render_table(in); return true; }

  if (owsh_eqi(cmd,"Select-Object")) {
    const char *plist = (const char*)0; uint32_t firstN=(uint32_t)-1, lastN=0, skipN=0; uint32_t ti; bool hasLast=false;
    for (ti=1; ti<nt; ti++) {
      if (owsh_eqi(toks[ti],"-First") && ti+1<nt) { firstN=(uint32_t)ow_atoi(toks[++ti]); continue; }
      if (owsh_eqi(toks[ti],"-Last") && ti+1<nt) { lastN=(uint32_t)ow_atoi(toks[++ti]); hasLast=true; continue; }
      if (owsh_eqi(toks[ti],"-Skip") && ti+1<nt) { skipN=(uint32_t)ow_atoi(toks[++ti]); continue; }
      if (owsh_eqi(toks[ti],"-Property") || owsh_eqi(toks[ti],"-Prop")) { if (ti+1<nt) plist=toks[++ti]; continue; }
      if (!plist) plist=toks[ti];
    }
    {
      uint32_t start=skipN; uint32_t end=in->count;
      if (hasLast) { start = (in->count>lastN)?(in->count-lastN):0; end=in->count; }
      else if (firstN!=(uint32_t)-1) { end = (start+firstN < in->count)?(start+firstN):in->count; }
      for (i=start; i<end && out->count<OWSH_OBJ_MAX; i++) {
        OwshObj *src=&in->items[i]; OwshObj *dst=owsh_pipe_add(out, src->type_name);
        char sel[128]; char *pname;
        if (!dst) break;
        if (!plist) { owsh_obj_copy(dst,src); continue; }
        ow_strncpy(sel, plist, sizeof(sel)); sel[sizeof(sel)-1]='\0';
        pname = ow_strtok(sel, ",");
        while (pname) {
          const OwshProp *p = owsh_prop_get(src, pname);
          if (p) { if (p->type==OWSH_VT_INT) owsh_prop_set_int(dst,p->name,p->ival); else if (p->type==OWSH_VT_BOOL) owsh_prop_set_bool(dst,p->name,p->ival!=0); else owsh_prop_set_str(dst,p->name,p->sval); }
          pname = ow_strtok((void*)0, ",");
        }
        if (dst->prop_count==0) owsh_obj_copy(dst, src);
      }
    }
    return true;
  }

  if (owsh_eqi(cmd,"Where-Object")) {
    char body[256];
    if (owsh_parse_scriptblock(stage, body, sizeof(body))) {
      /* scriptblock form: $_.Prop -eq Value  or $_.Prop */
      char bt[OWSH_TOK_MAX][128]; uint32_t bnt = owsh_tokenize(body, bt, OWSH_TOK_MAX);
      const char *prop=(const char*)0,*op="-eq",*val="True";
      if (bnt >= 3) { prop = (bt[0][0]=='$' && bt[0][1]=='_' && bt[0][2]=='.') ? bt[0]+3 : bt[0]; op=bt[1]; val=bt[2]; }
      else if (bnt == 1) { prop = (bt[0][0]=='$' && bt[0][1]=='_' && bt[0][2]=='.') ? bt[0]+3 : bt[0]; op="-eq"; val="True"; }
      for (i=0;i<in->count && out->count<OWSH_OBJ_MAX;i++) {
        if (prop && owsh_obj_where_match(&in->items[i], prop, op, val)) out->items[out->count++] = in->items[i];
      }
      return true;
    } else {
      const char *prop=(const char*)0,*op2=(const char*)0,*val2=(const char*)0;
      if (nt >= 4 && owsh_eqi(toks[1],"-Property")) { prop=toks[2]; op2=(nt>=5)?toks[3]:"-eq"; val2=(nt>=6)?toks[4]:""; }
      else if (nt >= 4) { prop=toks[1]; op2=toks[2]; val2=toks[3]; }
      else if (nt >= 3) { prop=toks[1]; op2="-eq"; val2=toks[2]; }
      if (!prop||!val2) { ow_memcpy(out, in, sizeof(*out)); return true; }
      for (i=0;i<in->count && out->count<OWSH_OBJ_MAX;i++) {
        if (owsh_obj_where_match(&in->items[i], prop, op2, val2)) out->items[out->count++] = in->items[i];
      }
      return true;
    }
  }

  if (owsh_eqi(cmd,"ForEach-Object")) {
    char body[256];
    if (owsh_parse_scriptblock(stage, body, sizeof(body))) {
      /* scriptblock form: $_.Prop */
      char expr[128];
      for (i=0;i<in->count && out->count<OWSH_OBJ_MAX;i++) {
        if (owsh_eval_expr(&in->items[i], body, expr, sizeof(expr))) {
          OwshObj *o=owsh_pipe_add(out,"PSNote");
          if (o) owsh_prop_set_str(o,"Value", expr);
        }
      }
      return true;
    } else {
      const char *prop = (nt>=2)?toks[1]:(const char*)0;
      if (prop && owsh_eqi(prop,"-MemberName")) prop = (nt>=3)?toks[2]:(const char*)0;
      if (!prop) { *out=*in; return true; }
      for (i=0;i<in->count && out->count<OWSH_OBJ_MAX;i++) {
        const OwshProp *p = owsh_prop_get(&in->items[i], prop);
        if (p) { OwshObj *o=owsh_pipe_add(out,"PSNote"); if(o){ if(p->type==OWSH_VT_INT) owsh_prop_set_int(o,prop,p->ival); else owsh_prop_set_str(o,prop,p->sval);} }
      }
      return true;
    }
  }

  if (owsh_eqi(cmd,"Sort-Object")) {
    const char *prop = (nt>=2)?toks[1]:(const char*)0;
    bool desc = false; uint32_t a;
    if (prop && owsh_eqi(prop,"-Property")) prop = (nt>=3)?toks[2]:(const char*)0;
    if (nt>=2 && owsh_eqi(toks[nt-1],"-Descending")) desc=true;
    ow_memcpy(out, in, sizeof(*out));
    if (!prop || out->count < 2) return true;
    for (a=1;a<out->count;a++){ OwshObj key=out->items[a]; const OwshProp *kp=owsh_prop_get(&key,prop); int64_t kv=kp?kp->ival:0; int bidx=(int)a-1; while(bidx>=0){ const OwshProp *bp=owsh_prop_get(&out->items[bidx],prop); int64_t bv=bp?bp->ival:0; bool swapv=false; if(kp && bp && kp->type==OWSH_VT_INT && bp->type==OWSH_VT_INT) swapv = desc ? (bv < kv) : (bv > kv); else { const char *bs=bp?bp->sval:""; const char *ks=kp?kp->sval:""; int cmpv=0; while(*bs&&*ks){ char ca=*bs,cb=*ks; if(ca>='A'&&ca<='Z')ca=(char)(ca+32); if(cb>='A'&&cb<='Z')cb=(char)(cb+32); if(ca!=cb){cmpv=(ca<cb)?-1:1;break;} bs++; ks++; } if(cmpv==0) cmpv=(*bs==*ks)?0:(*bs<*ks?-1:1); swapv = desc ? (cmpv < 0) : (cmpv > 0); }
        if(!swapv) break;
        out->items[bidx+1]=out->items[bidx];
        bidx--;
      }
      out->items[bidx+1]=key;
    }
    return true;
  }

  if (owsh_eqi(cmd,"Measure-Object")) {
    const char *prop=(nt>=2)?toks[1]:(const char*)0; int64_t sum=0; int64_t minv=0,maxv=0; uint32_t n=0; bool has=false;
    if (prop && owsh_eqi(prop,"-Property")) prop=(nt>=3)?toks[2]:(const char*)0;
    for (i=0;i<in->count;i++){ const OwshProp *p = prop?owsh_prop_get(&in->items[i],prop):(const OwshProp*)0; if(p && p->type==OWSH_VT_INT){ if(!has){minv=maxv=p->ival; has=true;} if(p->ival<minv)minv=p->ival; if(p->ival>maxv)maxv=p->ival; sum+=p->ival; n++; } }
    { OwshObj *o=owsh_pipe_add(out,"OW.MeasureInfo"); if(o){ owsh_prop_set_int(o,"Count",(int64_t)in->count); if(prop) owsh_prop_set_str(o,"Property",prop); if(has){ owsh_prop_set_int(o,"Sum",sum); owsh_prop_set_int(o,"Average", n?(sum/(int64_t)n):0); owsh_prop_set_int(o,"Minimum",minv); owsh_prop_set_int(o,"Maximum",maxv);} } }
    return true;
  }
  if (owsh_eqi(cmd,"Tee-Object")) {
    /* pass-through; side-effect printing */
    owsh_render_table(in);
    for (i=0;i<in->count && out->count<OWSH_OBJ_MAX;i++) { ow_memcpy(&out->items[out->count], &in->items[i], sizeof(OwshObj)); out->count++; }
    return true;
  }
  if (owsh_eqi(cmd,"Get-Unique")) {
    const char *prop=(nt>=2)?toks[1]:(const char*)0; const char *last="";
    for (i=0;i<in->count && out->count<OWSH_OBJ_MAX;i++){ const OwshProp *p = prop?owsh_prop_get(&in->items[i],prop):((in->items[i].prop_count>0)?&in->items[i].props[0]:(const OwshProp*)0); const char *v=p?p->sval:""; if(i==0 || !owsh_eqi(v,last)){ { ow_memcpy(&out->items[out->count], &in->items[i], sizeof(OwshObj)); out->count++; } last=v; } }
    return true;
  }
  if (owsh_eqi(cmd,"Group-Object")) {
    const char *prop=(nt>=2)?toks[1]:((nt>=1)?"Name":"Name");
    if (prop && owsh_eqi(prop,"-Property")) prop=(nt>=3)?toks[2]:"Name";
    for (i=0;i<in->count && out->count<OWSH_OBJ_MAX;i++){ const OwshProp *p=owsh_prop_get(&in->items[i],prop); const char *v=p?p->sval:""; uint32_t j; bool found=false; for(j=0;j<out->count;j++){ const OwshProp *gp=owsh_prop_get(&out->items[j],"Name"); if(gp && owsh_eqi(gp->sval,v)){ /* increment count */ const OwshProp *cp=owsh_prop_get(&out->items[j],"Count"); if(cp){ /* rebuild count prop */ uint32_t k; for(k=0;k<out->items[j].prop_count;k++){ if(ow_strcmp(out->items[j].props[k].name,"Count")==0){ out->items[j].props[k].ival++; { int64_t num=out->items[j].props[k].ival; uint64_t uv=(uint64_t)num; char tmp[32]; int ii=0,jj=0; if(uv==0)tmp[ii++]='0'; while(uv>0&&ii<30){tmp[ii++]=(char)('0'+(uv%10u));uv/=10u;} while(ii>0&&jj<31)out->items[j].props[k].sval[jj++]=tmp[--ii]; out->items[j].props[k].sval[jj]='\0'; } break; } } } found=true; break; } }
      if(!found){ OwshObj *o=owsh_pipe_add(out,"OW.GroupInfo"); if(o){ owsh_prop_set_str(o,"Name",v); owsh_prop_set_int(o,"Count",1); } }
    }
    return true;
  }
  if (owsh_eqi(cmd,"Compare-Object")) {
    ow_kprintf("[OWSH] Compare-Object: provide two object streams via pipeline in a future pass; basic name compare unavailable.\r\n");
    return true;
  }

  if (owsh_eqi(cmd,"Get-Member")) {
    if (in->count == 0) { ow_kprintf("[OWSH] Get-Member: no input object. Pipe objects to Get-Member.\r\n"); return true; }
    { const OwshObj *src=&in->items[0]; uint32_t j; for (j=0;j<src->prop_count;j++){ OwshObj *o=owsh_pipe_add(out,"MemberDefinition"); if(!o) break; owsh_prop_set_str(o,"Name",src->props[j].name); owsh_prop_set_str(o,"MemberType","Property"); owsh_prop_set_str(o,"Definition",src->props[j].type==OWSH_VT_INT?"Int64":(src->props[j].type==OWSH_VT_BOOL?"Boolean":"String")); } }
    return true;
  }

  if (owsh_eqi(cmd,"Get-Command")) { owsh_emit_get_command(out); return true; }
  if (owsh_eqi(cmd,"Get-Variable")) { owsh_emit_get_variable(out); return true; }
  if (owsh_eqi(cmd,"Set-Variable")) {
    const char *name=(nt>=2)?toks[1]:(const char*)0; const char *val=(nt>=3)?toks[2]:"";
    if (name && owsh_eqi(name,"-Name")) { name=(nt>=3)?toks[2]:(const char*)0; val=(nt>=5 && owsh_eqi(toks[3],"-Value"))?toks[4]:((nt>=4)?toks[3]:""); }
    if (!name) { ow_kprintf("[OWSH] Set-Variable: missing -Name\r\n"); owsh_set_error("Set-Variable missing name"); return true; }
    owsh_var_set(name,val);
    { OwshObj *o=owsh_pipe_add(out,"PSVariable"); if(o){owsh_prop_set_str(o,"Name",name); owsh_prop_set_str(o,"Value",val);} }
    return true;
  }

  /* --- OWsh cmdlet surface (OS-native, no .NET) --- */
  if (owsh_eqi(cmd,"Get-Help")) {
    const char *topic = (nt>=2)?toks[1]:(const char*)0;
    if (topic) {
      const char *syn = "OWsh command.";
      if (owsh_eqi(topic,"Get-ChildItem")) syn="Lists directory entries (OWFS/VFS) as objects.";
      else if (owsh_eqi(topic,"Get-Content")) syn="Reads file/content from VFS.";
      else if (owsh_eqi(topic,"Set-Content")) syn="Writes content to a file in VFS/OWFS.";
      else if (owsh_eqi(topic,"Get-Status")) syn="Shows kernel/system status as an object.";
      else if (owsh_eqi(topic,"Get-Process")) syn="Shows running process/shell objects (debug model).";
      else if (owsh_eqi(topic,"Get-Service")) syn="Shows kernel-managed service state.";
      else if (owsh_eqi(topic,"Select-Object")) syn="Selects properties or -First/-Last/-Skip objects.";
      else if (owsh_eqi(topic,"Where-Object")) syn="Filters objects by property comparison or scriptblock.";
      else if (owsh_eqi(topic,"ForEach-Object")) syn="Projects/transforms objects by property or scriptblock.";
      else if (owsh_eqi(topic,"New-OWObject")) syn="Creates an OWsh custom object (-TypeName -Property k=v,...).";
      { OwshObj *o=owsh_pipe_add(out,"OW.HelpInfo"); if(o){owsh_prop_set_str(o,"Name",topic); owsh_prop_set_str(o,"Category","Cmdlet"); owsh_prop_set_str(o,"Synopsis",syn); owsh_prop_set_str(o,"Shell","OWsh (no .NET)");} if(is_last) owsh_render_list(out); return true; }
    }
    owsh_emit_get_command(out); if(is_last) owsh_render_table(out); return true;
  }
  if (owsh_eqi(cmd,"Get-Alias")) { static const char *a[][2]={{"gci","Get-ChildItem"},{"ls","Get-ChildItem"},{"dir","Get-ChildItem"},{"sl","Set-Location"},{"cd","Set-Location"},{"gl","Get-Location"},{"pwd","Get-Location"},{"gc","Get-Content"},{"cat","Get-Content"},{"sc","Set-Content"},{"cls","Clear-Host"},{"ft","Format-Table"},{"fl","Format-List"},{"?","Where-Object"},{"%","ForEach-Object"},{"gps","Get-Process"},{"ps","Get-Process"},{"gal","Get-Alias"},{"gcm","Get-Command"},{"gv","Get-Variable"},{"sv","Set-Variable"},{"gm","Get-Member"},{"iex","Invoke-Expression"},{"oh","Out-Host"}}; uint32_t k; for(k=0;k<sizeof(a)/sizeof(a[0]);k++){OwshObj *o=owsh_pipe_add(out,"OW.AliasInfo"); if(o){owsh_prop_set_str(o,"Name",a[k][0]); owsh_prop_set_str(o,"Definition",a[k][1]);}} if(is_last) owsh_render_table(out); return true; }
  if (owsh_eqi(cmd,"Set-Alias")) { ow_kprintf("[OWSH] Set-Alias: alias table is built-in in this runtime; custom aliases not persisted.\r\n"); return true; }
  if (owsh_eqi(cmd,"Get-History")) { ow_kprintf("[OWSH] History: available in interactive session (Up/Down recall). No persistent store.\r\n"); return true; }
  if (owsh_eqi(cmd,"Clear-History")) { ow_kprintf("[OWSH] History cleared (session).\r\n"); return true; }

  if (owsh_eqi(cmd,"Get-ComputerInfo")) { OwshObj *o=owsh_pipe_add(out,"OW.ComputerInfo"); if(o){owsh_prop_set_str(o,"OsName","OpenWindows"); owsh_prop_set_str(o,"OsEdition","OWdev"); owsh_prop_set_str(o,"Shell","OWsh"); owsh_prop_set_str(o,"ShellEdition","OWsh (no .NET)"); owsh_prop_set_str(o,"Kernel","OpenWindows Kernel");} if(is_last) owsh_render_list(out); return true; }
  if (owsh_eqi(cmd,"Get-Uptime")) { OwshObj *o=owsh_pipe_add(out,"OW.Uptime"); if(o){owsh_prop_set_str(o,"Uptime","see kernel uptime counter"); owsh_prop_set_str(o,"Source","Kernel");} if(is_last) owsh_render_list(out); return true; }
  if (owsh_eqi(cmd,"Get-TimeZone")) { OwshObj *o=owsh_pipe_add(out,"OW.TimeZone"); if(o){owsh_prop_set_str(o,"Id","UTC"); owsh_prop_set_str(o,"DisplayName","Coordinated Universal Time");} if(is_last) owsh_render_list(out); return true; }
  if (owsh_eqi(cmd,"Get-Random")) { static uint32_t seed=2463534242u; uint32_t maxv=(nt>=2)?(uint32_t)ow_atoi(toks[1]):32768u; seed = seed*1664525u+1013904223u; { uint32_t v = (maxv? (seed%maxv):seed); OwshObj *o=owsh_pipe_add(out,"OW.Random"); if(o){owsh_prop_set_int(o,"Value",(int64_t)v);} if(is_last) owsh_render_table(out); } return true; }
  if (owsh_eqi(cmd,"Get-Error")) { OwshObj *o=owsh_pipe_add(out,"OW.ErrorRecord"); if(o){owsh_prop_set_str(o,"Message", g_OwshLastError[0]?g_OwshLastError:"(none)"); owsh_prop_set_str(o,"Source","OWsh");} if(is_last) owsh_render_list(out); return true; }

  if (owsh_eqi(cmd,"Get-Process")) {
    uint32_t pc = OwPsGetProcessCount(); uint32_t pi;
    if (pc == 0) { OwshObj *o=owsh_pipe_add(out,"OW.Process"); if(o){owsh_prop_set_str(o,"Name","kernel"); owsh_prop_set_int(o,"Id",0); owsh_prop_set_str(o,"State","Running"); owsh_prop_set_int(o,"Threads",0);} }
    for (pi=0; pi<pc && out->count<OWSH_OBJ_MAX; pi++) {
      OW_PROCESS_OBJECT *pobj = OwPsGetProcessByIndex(pi);
      if (pobj) { OwshObj *o=owsh_pipe_add(out,"OW.Process"); if(o){ owsh_prop_set_str(o,"Name", pobj->Name[0]?pobj->Name:"(unnamed)"); owsh_prop_set_int(o,"Id",(int64_t)pobj->ProcessId); owsh_prop_set_int(o,"ParentId",(int64_t)pobj->ParentProcessId); owsh_prop_set_str(o,"State", pobj->State==OW_PS_PROC_RUNNING?"Running":(pobj->State==OW_PS_PROC_TERMINATED?"Terminated":"Created")); owsh_prop_set_int(o,"Threads",(int64_t)pobj->ThreadCount); owsh_prop_set_int(o,"ExitStatus",(int64_t)pobj->ExitStatus); } }
    }
    if (is_last) owsh_render_table(out);
    return true;
  }
  if (owsh_eqi(cmd,"Stop-Process")) {
    const char *id=(nt>=2)?toks[1]:(const char*)0; OW_STATUS st;
    if (!id) { ow_kprintf("[OWSH] Stop-Process: usage Stop-Process <Id>\r\n"); return true; }
    st = OwPsTerminateProcessById((uint32_t)ow_atoi(id), 15);
    if (st==OW_SUCCESS) ow_kprintf("[OWSH] Stop-Process: terminated pid %s\r\n", id);
    else ow_kprintf("[OWSH] Stop-Process: failed (0x%X)\r\n", (unsigned int)st);
    return true;
  }
  if (owsh_eqi(cmd,"Get-Service")) {
    OwshObj *o=owsh_pipe_add(out,"OW.Service"); if(o){owsh_prop_set_str(o,"Name","owfs"); owsh_prop_set_str(o,"DisplayName","OWFS Primary Volume"); owsh_prop_set_str(o,"Status", OwVfsIsPrimaryMounted()?"Running":"Stopped"); owsh_prop_set_str(o,"Type","Storage");}
    o=owsh_pipe_add(out,"OW.Service"); if(o){owsh_prop_set_str(o,"Name","usfs"); owsh_prop_set_str(o,"DisplayName","USFS Secure Volume"); owsh_prop_set_str(o,"Status", OwVfsIsSecureMounted()?"Running":"Stopped"); owsh_prop_set_str(o,"Type","Storage");}
    o=owsh_pipe_add(out,"OW.Service"); if(o){owsh_prop_set_str(o,"Name","runlevel"); owsh_prop_set_str(o,"DisplayName","Runlevel Manager"); owsh_prop_set_str(o,"Status","Running"); owsh_prop_set_str(o,"Type","System");}
    o=owsh_pipe_add(out,"OW.Service"); if(o){owsh_prop_set_str(o,"Name","acpi"); owsh_prop_set_str(o,"DisplayName","ACPI Platform"); owsh_prop_set_str(o,"Status","Running"); owsh_prop_set_str(o,"Type","Platform");}
    if(is_last) owsh_render_table(out);
    return true;
  }
  if (owsh_eqi(cmd,"Start-Service")) {
    const char *name=(nt>=2)?toks[1]:(const char*)0; OW_STATUS st=(OW_STATUS)0xC0000002; /* not supported */
    if(!name){ ow_kprintf("[OWSH] Start-Service: missing -Name\r\n"); return true; }
    if (owsh_eqi(name,"owfs")) st = OwVfsMountPrimary();
    else if (owsh_eqi(name,"usfs")) st = OwVfsMountSecure();
    else { ow_kprintf("[OWSH] Start-Service: unknown service '%s'\r\n", name); return true; }
    ow_kprintf(st==OW_SUCCESS?"[OWSH] Start-Service: %s started\r\n":"[OWSH] Start-Service: %s failed (0x%X)\r\n", name, (unsigned int)st);
    return true;
  }
  if (owsh_eqi(cmd,"Stop-Service")) {
    const char *name=(nt>=2)?toks[1]:(const char*)0; OW_STATUS st=(OW_STATUS)0xC0000002; /* not supported */
    if(!name){ ow_kprintf("[OWSH] Stop-Service: missing -Name\r\n"); return true; }
    if (owsh_eqi(name,"owfs")) st = OwFsOwfsUnmount();
    else { ow_kprintf("[OWSH] Stop-Service: service '%s' cannot be stopped in this runtime\r\n", name); return true; }
    ow_kprintf(st==OW_SUCCESS?"[OWSH] Stop-Service: %s stopped\r\n":"[OWSH] Stop-Service: %s failed (0x%X)\r\n", name, (unsigned int)st);
    return true;
  }
  if (owsh_eqi(cmd,"Restart-Service")) {
    const char *name=(nt>=2)?toks[1]:(const char*)0;
    if(!name){ ow_kprintf("[OWSH] Restart-Service: missing -Name\r\n"); return true; }
    if (owsh_eqi(name,"owfs")) { (void)OwFsOwfsUnmount(); ow_kprintf(OwVfsMountPrimary()==OW_SUCCESS?"[OWSH] Restart-Service: owfs restarted\r\n":"[OWSH] Restart-Service: owfs restart failed\r\n"); return true; }
    ow_kprintf("[OWSH] Restart-Service: service '%s' cannot be restarted in this runtime\r\n", name); return true;
  }

  if (owsh_eqi(cmd,"Resolve-Path")) { const char *p=(nt>=2)?toks[1]:g_CwdPath; char outp[256]; uint32_t ino; if(shell_resolve_path(g_CwdInode,g_CwdPath,p,&ino,outp,sizeof(outp))){ OwshObj *o=owsh_pipe_add(out,"OW.PathInfo"); if(o){owsh_prop_set_str(o,"Path",outp); owsh_prop_set_int(o,"Inode",(int64_t)ino);} if(is_last) owsh_render_table(out);} else { ow_kprintf("[OWSH] Resolve-Path: not found: %s\r\n", p); owsh_set_error("Path not found"); } return true; }
  if (owsh_eqi(cmd,"Test-Path")) { const char *p=(nt>=2)?toks[1]:""; char outp[256]; uint32_t ino; bool exists=shell_resolve_path(g_CwdInode,g_CwdPath,p,&ino,outp,sizeof(outp)); OwshObj *o=owsh_pipe_add(out,"OW.Bool"); if(o){owsh_prop_set_bool(o,"Exists",exists); owsh_prop_set_str(o,"Path",p);} if(is_last) owsh_render_table(out); return true; }
  if (owsh_eqi(cmd,"Join-Path")) { char joined[256]; const char *a=(nt>=2)?toks[1]:""; const char *b=(nt>=3)?toks[2]:""; size_t la=ow_strlen(a), lb=ow_strlen(b), j=0; size_t i2; for(i2=0;i2<la && j+1<sizeof(joined);i2++) joined[j++]=a[i2]; if(j>0 && joined[j-1]!='/' && lb>0 && b[0]!='/') joined[j++]='/'; for(i2=0;i2<lb && j+1<sizeof(joined);i2++) joined[j++]=b[i2]; joined[j]='\0'; { OwshObj *o=owsh_pipe_add(out,"OW.PathInfo"); if(o){owsh_prop_set_str(o,"Path",joined);} if(is_last) owsh_render_table(out);} return true; }
  if (owsh_eqi(cmd,"Split-Path")) { const char *p=(nt>=2)?toks[1]:g_CwdPath; char parent[256]; size_t L=ow_strlen(p), k; ow_strncpy(parent,p,sizeof(parent)); parent[sizeof(parent)-1]='\0'; for(k=L; k>0; k--) { if(parent[k-1]=='/'){ if(k==1) parent[1]='\0'; else parent[k-1]='\0'; break; } } if(k==0){ ow_strncpy(parent,".",sizeof(parent)); } { OwshObj *o=owsh_pipe_add(out,"OW.PathInfo"); if(o){owsh_prop_set_str(o,"Parent",parent); owsh_prop_set_str(o,"Path",p);} if(is_last) owsh_render_table(out);} return true; }

  if (owsh_eqi(cmd,"Get-Item")) { const char *p=(nt>=2)?toks[1]:g_CwdPath; char outp[256]; uint32_t ino; if(shell_resolve_path(g_CwdInode,g_CwdPath,p,&ino,outp,sizeof(outp))){ OwshObj *o=owsh_pipe_add(out,"OW.Item"); if(o){owsh_prop_set_str(o,"Path",outp); owsh_prop_set_int(o,"Inode",(int64_t)ino);} if(is_last) owsh_render_table(out);} else { ow_kprintf("[OWSH] Get-Item: not found: %s\r\n", p); } return true; }
  if (owsh_eqi(cmd,"New-Item")) { const char *name=(nt>=2)?toks[1]:(const char*)0; uint32_t ino=0; if(!name){ ow_kprintf("[OWSH] New-Item: missing -Path/-Name\r\n"); return true; } if(nt>=3 && owsh_eqi(toks[2],"-ItemType") && nt>=4 && owsh_eqi(toks[3],"Directory")) { OW_STATUS st=OwFsOwfsMkdir(name,&ino); ow_kprintf(st==OW_SUCCESS?"[OWSH] New-Item: directory created: %s\r\n":"[OWSH] New-Item: failed (0x%X)\r\n", st==OW_SUCCESS?name:"", (unsigned int)st); } else { OW_STATUS st=OwFsOwfsCreate(name,&ino); ow_kprintf(st==OW_SUCCESS?"[OWSH] New-Item: created: %s\r\n":"[OWSH] New-Item: failed (0x%X)\r\n", st==OW_SUCCESS?name:"", (unsigned int)st); } return true; }
  if (owsh_eqi(cmd,"Remove-Item")) {
    const char *name=(nt>=2)?toks[1]:(const char*)0; OW_STATUS st;
    if(!name){ ow_kprintf("[OWSH] Remove-Item: missing -Path\r\n"); return true; }
    st = OwVfsDeleteFile(name);
    if (st != OW_SUCCESS) st = OwFsOwfsDelete(name);
    if (st == OW_SUCCESS) { OwshObj *o=owsh_pipe_add(out,"OW.Item"); if(o){owsh_prop_set_str(o,"Path",name); owsh_prop_set_str(o,"Status","Removed");} if(is_last) owsh_render_table(out); }
    else { ow_kprintf("[OWSH] Remove-Item: failed (0x%X) %s\r\n",(unsigned int)st,name); owsh_set_error("Remove-Item failed"); }
    return true;
  }
  if (owsh_eqi(cmd,"Clear-Content")) {
    const char *name=(nt>=2)?toks[1]:(const char*)0; OW_STATUS st;
    if(!name){ ow_kprintf("[OWSH] Clear-Content: missing -Path\r\n"); return true; }
    st = OwVfsWriteFile(name, (const uint8_t*)"", 0);
    if (st != OW_SUCCESS) st = OwFsOwfsWrite(name, (const uint8_t*)"", 0);
    if (st == OW_SUCCESS) ow_kprintf("[OWSH] Clear-Content: cleared %s\r\n", name);
    else { ow_kprintf("[OWSH] Clear-Content: failed (0x%X) %s\r\n",(unsigned int)st,name); owsh_set_error("Clear-Content failed"); }
    return true;
  }
  if (owsh_eqi(cmd,"Set-Content")) {
    const char *name=(nt>=2)?toks[1]:(const char*)0; const char *text=(nt>=3)?toks[2]:""; OW_STATUS st;
    if(!name){ ow_kprintf("[OWSH] Set-Content: missing -Path\r\n"); return true; }
    st = OwVfsWriteFile(name, (const uint8_t*)text, (uint32_t)ow_strlen(text));
    if (st != OW_SUCCESS) { uint32_t ino=0; (void)OwFsOwfsCreate(name,&ino); st = OwFsOwfsWrite(name, (const uint8_t*)text, (uint32_t)ow_strlen(text)); }
    if (st == OW_SUCCESS) ow_kprintf("[OWSH] Set-Content: wrote %s\r\n", name);
    else { ow_kprintf("[OWSH] Set-Content: failed (0x%X) %s\r\n",(unsigned int)st,name); owsh_set_error("Set-Content failed"); }
    return true;
  }
  if (owsh_eqi(cmd,"Out-File")) {
    const char *name=(nt>=2)?toks[1]:(const char*)0; const char *text=(nt>=3)?toks[2]:""; OW_STATUS st;
    if(!name){ ow_kprintf("[OWSH] Out-File: missing -FilePath\r\n"); return true; }
    st = OwVfsWriteFile(name, (const uint8_t*)text, (uint32_t)ow_strlen(text));
    if (st != OW_SUCCESS) { OwFsOwfsCreate(name, (uint32_t*)0); st = OwFsOwfsWrite(name, (const uint8_t*)text, (uint32_t)ow_strlen(text)); }
    if (st == OW_SUCCESS) ow_kprintf("[OWSH] Out-File: wrote %s\r\n", name);
    else { ow_kprintf("[OWSH] Out-File: failed (0x%X) %s\r\n",(unsigned int)st,name); owsh_set_error("Out-File failed"); }
    return true;
  }
  if (owsh_eqi(cmd,"Add-Content")) {
    const char *name=(nt>=2)?toks[1]:(const char*)0; const char *text=(nt>=3)?toks[2]:""; uint8_t buf[512]; uint32_t got=0; OW_STATUS st;
    if(!name){ ow_kprintf("[OWSH] Add-Content: missing -Path\r\n"); return true; }
    got = OwVfsReadFile(name, buf, sizeof(buf)-1);
    if (got == 0) { got = 0; (void)OwFsOwfsRead(name, buf, sizeof(buf)-1, &got); }
    { uint32_t tlen=(uint32_t)ow_strlen(text); if (got + tlen > sizeof(buf)-1) tlen = (uint32_t)(sizeof(buf)-1-got); ow_memcpy(buf+got, text, tlen); got += tlen; }
    st = OwVfsWriteFile(name, buf, got);
    if (st != OW_SUCCESS) st = OwFsOwfsWrite(name, buf, got);
    if (st == OW_SUCCESS) ow_kprintf("[OWSH] Add-Content: appended to %s\r\n", name);
    else { ow_kprintf("[OWSH] Add-Content: failed (0x%X) %s\r\n",(unsigned int)st,name); owsh_set_error("Add-Content failed"); }
    return true;
  }
  if (owsh_eqi(cmd,"Copy-Item")) {
    const char *src=(nt>=2)?toks[1]:(const char*)0; const char *dst=(nt>=3)?toks[2]:(const char*)0; uint8_t buf[512]; uint32_t got=0; OW_STATUS st;
    if(!src||!dst){ ow_kprintf("[OWSH] Copy-Item: usage Copy-Item <src> <dst>\r\n"); return true; }
    got = OwVfsReadFile(src, buf, sizeof(buf)); if (got==0) { (void)OwFsOwfsRead(src, buf, sizeof(buf), &got); }
    st = OwVfsCreateFile(dst, 0); (void)st; st = OwVfsWriteFile(dst, buf, got);
    if (st != OW_SUCCESS) { uint32_t ino=0; (void)OwFsOwfsCreate(dst,&ino); st = OwFsOwfsWrite(dst, buf, got); }
    if (st == OW_SUCCESS) ow_kprintf("[OWSH] Copy-Item: %s -> %s (%u bytes)\r\n", src, dst, (unsigned)got);
    else { ow_kprintf("[OWSH] Copy-Item: failed (0x%X)\r\n",(unsigned int)st); owsh_set_error("Copy-Item failed"); }
    return true;
  }
  if (owsh_eqi(cmd,"Move-Item") || owsh_eqi(cmd,"Rename-Item")) {
    const char *src=(nt>=2)?toks[1]:(const char*)0; const char *dst=(nt>=3)?toks[2]:(const char*)0; uint8_t buf[512]; uint32_t got=0; OW_STATUS st;
    if(!src||!dst){ ow_kprintf("[OWSH] %s: usage %s <src> <dst>\r\n", cmd, cmd); return true; }
    got = OwVfsReadFile(src, buf, sizeof(buf)); if (got==0) { (void)OwFsOwfsRead(src, buf, sizeof(buf), &got); }
    st = OwVfsCreateFile(dst, 0); (void)st; st = OwVfsWriteFile(dst, buf, got);
    if (st != OW_SUCCESS) { uint32_t ino=0; (void)OwFsOwfsCreate(dst,&ino); st = OwFsOwfsWrite(dst, buf, got); }
    if (st == OW_SUCCESS) { OW_STATUS del = OwVfsDeleteFile(src); if (del!=OW_SUCCESS) del = OwFsOwfsDelete(src); if (del==OW_SUCCESS) ow_kprintf("[OWSH] %s: %s -> %s\r\n", cmd, src, dst); else ow_kprintf("[OWSH] %s: copied but source delete failed (0x%X)\r\n", cmd, (unsigned)del); }
    else { ow_kprintf("[OWSH] %s: failed (0x%X)\r\n", cmd, (unsigned int)st); owsh_set_error("Move/Rename failed"); }
    return true;
  }

  if (owsh_eqi(cmd,"Select-String")) { const char *pat=(nt>=2)?toks[1]:""; const char *txt=(nt>=3)?toks[2]:""; bool found=false; if(pat[0]&&txt[0]) { /* simple contains */ size_t lp=ow_strlen(pat), lt=ow_strlen(txt), i2; for(i2=0;i2+lp<=lt;i2++){ size_t k; bool ok=true; for(k=0;k<lp;k++){ char a=txt[i2+k],b=pat[k]; if(a>='A'&&a<='Z')a=(char)(a+32); if(b>='A'&&b<='Z')b=(char)(b+32); if(a!=b){ok=false;break;} } if(ok){found=true;break;} } } { OwshObj *o=owsh_pipe_add(out,"OW.MatchInfo"); if(o){owsh_prop_set_bool(o,"Matches",found); owsh_prop_set_str(o,"Pattern",pat); owsh_prop_set_str(o,"Input",txt);} if(is_last) owsh_render_table(out);} return true; }
  if (owsh_eqi(cmd,"ConvertTo-Json")) { if(in&&in->count>0){ uint32_t i2,j2; ow_kprintf("[\r\n"); for(i2=0;i2<in->count;i2++){ ow_kprintf("  {"); for(j2=0;j2<in->items[i2].prop_count;j2++){ ow_kprintf("%s\"%s\": \"%s\"", j2?", ":"", in->items[i2].props[j2].name, in->items[i2].props[j2].sval);} ow_kprintf("}%s\r\n", (i2+1<in->count)?",":""); } ow_kprintf("]\r\n"); } else { ow_kprintf("{}\r\n"); } return true; }
  if (owsh_eqi(cmd,"ConvertFrom-Json")||owsh_eqi(cmd,"ConvertTo-Text")) { ow_kprintf("[OWSH] %s: basic runtime converter; structured JSON parsing not implemented.\r\n", cmd); return true; }
  if (owsh_eqi(cmd,"Format-Hex")) { const char *t=(nt>=2)?toks[1]:""; size_t i2; for(i2=0;t[i2];i2++){ ow_kprintf("%02X ", (unsigned char)t[i2]); } ow_kprintf("\r\n"); return true; }
  if (owsh_eqi(cmd,"Format-Custom")) { if(in) owsh_render_list(in); return true; }
  if (owsh_eqi(cmd,"Out-Default")) { if(in) owsh_render_table(in); return true; }

  if (owsh_eqi(cmd,"Join-String")) { if(in&&in->count>0){ uint32_t i2; for(i2=0;i2<in->count;i2++){ const OwshProp *p=owsh_prop_get(&in->items[i2], nt>=2?toks[1]:"Value"); ow_kprintf("%s%s", i2?" ":"", p?p->sval:""); } ow_kprintf("\r\n"); } return true; }
  if (owsh_eqi(cmd,"Split-String")) { const char *t=(nt>=2)?toks[1]:""; char buf2[256]; char *part; ow_strncpy(buf2,t,sizeof(buf2)); buf2[sizeof(buf2)-1]='\0'; part=ow_strtok(buf2," "); while(part){ OwshObj *o=owsh_pipe_add(out,"OW.String"); if(o) owsh_prop_set_str(o,"Value",part); part=ow_strtok((void*)0," "); } if(is_last) owsh_render_table(out); return true; }
  if (owsh_eqi(cmd,"Start-Sleep")) { ow_kprintf("[OWSH] Start-Sleep: cooperative no-op in Ring 0 debug shell.\r\n"); return true; }
  if (owsh_eqi(cmd,"Test-Connection")) {
    const char *target=(nt>=2)?toks[1]:"loopback"; uint32_t ifid=0; uint64_t nexthop=0; OW_STATUS st;
    OwshObj *o=owsh_pipe_add(out,"OW.NetProbe"); if(o){ owsh_prop_set_str(o,"Target",target); owsh_prop_set_str(o,"Protocol","OWNet/RouteProbe"); owsh_prop_set_str(o,"Stack","Prototype"); }
    st = OwNetLookupRoute((OW_ROUTE_ADDR)0, &ifid, &nexthop);
    if(o){ owsh_prop_set_str(o,"RouteLookup", st==OW_SUCCESS?"Resolved":"NoRoute"); owsh_prop_set_int(o,"InterfaceId",(int64_t)ifid); }
    if(is_last) owsh_render_list(out);
    return true;
  }
  if (owsh_eqi(cmd,"Read-Host")) { ow_kprintf("[OWSH] Read-Host: interactive input is handled by the shell prompt.\r\n"); return true; }
  if (owsh_eqi(cmd,"Write-Progress")) { ow_kprintf("[OWSH] Progress: %s\r\n", (nt>=2)?toks[1]:"..."); return true; }
  if (owsh_eqi(cmd,"Invoke-Item")) { ow_kprintf("[OWSH] Invoke-Item: no desktop item launcher in Ring 0 shell.\r\n"); return true; }
  if (owsh_eqi(cmd,"Show-Command")) { owsh_emit_get_command(out); if(is_last) owsh_render_table(out); return true; }
  if (owsh_eqi(cmd,"Wait-Event")) { ow_kprintf("[OWSH] Wait-Event: no event queue in debug shell.\r\n"); return true; }

  if (owsh_eqi(cmd,"Get-OWMemory")) { return owsh_eqi(cmd,"status")?false:(owsh_exec_stage("Get-Status", in, out, is_last)); }
  if (owsh_eqi(cmd,"Get-OWStorage")) { OwshObj *o=owsh_pipe_add(out,"OW.Storage"); if(o){owsh_prop_set_str(o,"PrimaryVFS", OwVfsIsPrimaryMounted()?"Mounted":"NotMounted"); owsh_prop_set_str(o,"SecureVFS", OwVfsIsSecureMounted()?"Mounted":"NotMounted");} if(is_last) owsh_render_table(out); return true; }
  if (owsh_eqi(cmd,"Get-OWNetwork")) { uint32_t ifid=0; uint64_t nexthop=0; OW_STATUS st=OwNetLookupRoute((OW_ROUTE_ADDR)0,&ifid,&nexthop); OwshObj *o=owsh_pipe_add(out,"OW.Network"); if(o){owsh_prop_set_str(o,"Stack","OWNet Prototype"); owsh_prop_set_str(o,"Hostname", OwNetGetHostname()?OwNetGetHostname():"(none)"); owsh_prop_set_str(o,"DefaultRoute", st==OW_SUCCESS?"Present":"None"); owsh_prop_set_int(o,"InterfaceId",(int64_t)ifid);} if(is_last) owsh_render_list(out); return true; }
  if (owsh_eqi(cmd,"Get-OWSecurity")) { OwshObj *o=owsh_pipe_add(out,"OW.Security"); if(o){owsh_prop_set_str(o,"CIS","Enabled"); owsh_prop_set_str(o,"DevTrust","Opt-in only");} if(is_last) owsh_render_table(out); return true; }
  if (owsh_eqi(cmd,"Get-OWDriver")) { ow_kprintf("[OWSH] Get-OWDriver: use 'load <path> <tier>' and runlevel features.\r\n"); return true; }

  /* Producers */

  if (owsh_eqi(cmd,"Get-Status")) {
    OwshObj *o=owsh_pipe_add(out,"SystemStatus"); uint64_t fwb=OwMemFirmwareBytes();
    if(o){ owsh_prop_set_int(o,"KernelPagesUsed",(int64_t)OwMemPagesUsed()); owsh_prop_set_int(o,"KernelPagesTotal",(int64_t)OwMemPagesTotal()); owsh_prop_set_int(o,"FirmwareMiB",(int64_t)(fwb/(1024ULL*1024ULL))); owsh_prop_set_str(o,"VfsPrimary",OwVfsIsPrimaryMounted()?"Mounted":"NotMounted"); owsh_prop_set_str(o,"VfsSecure",OwVfsIsSecureMounted()?"Mounted":"NotMounted"); owsh_prop_set_str(o,"Cwd",g_CwdPath); }
    if (is_last) owsh_render_table(out);
    return true;
  }
  if (owsh_eqi(cmd,"Get-Location")) {
    OwshObj *o=owsh_pipe_add(out,"PathInfo"); if(o){ owsh_prop_set_str(o,"Path",g_CwdPath); owsh_prop_set_int(o,"Inode",(int64_t)g_CwdInode); owsh_prop_set_str(o,"Provider","OWFS"); }
    if (is_last) owsh_render_table(out);
    return true;
  }
  if (owsh_eqi(cmd,"Get-Runlevel")) {
    const char *sub = (nt>=2)?toks[1]:(const char*)0;
    if (!sub || owsh_eqi(sub,"status")) {
      const OW_RUNLEVEL_DEF *rl=OwRunlevelCurrent(); OwshObj *o=owsh_pipe_add(out,"Runlevel");
      if(o){ owsh_prop_set_int(o,"Level", rl?(int64_t)rl->Level:0); owsh_prop_set_str(o,"Name", rl?rl->Name:"?"); owsh_prop_set_int(o,"Target",(int64_t)OwRunlevelGetTarget()); owsh_prop_set_int(o,"Transitions",(int64_t)OwRunlevelTransitions()); }
      if (is_last) owsh_render_table(out);
      return true;
    }
    return false;
  }
  if (owsh_eqi(cmd,"Get-ChildItem")) {
    const char *target=(nt>=2)?toks[1]:(const char*)0; uint32_t inode=g_CwdInode; char path[sizeof(g_CwdPath)];
    OWFS_ENUM_ENTRY entries[32]; uint32_t count=0, i2; OW_STATUS lst;
    ow_strncpy(path,g_CwdPath,sizeof(path)); path[sizeof(path)-1]='\0';
    if (target && !shell_resolve_path(g_CwdInode,g_CwdPath,target,&inode,path,sizeof(path))) { ow_kprintf("[OWSH] Get-ChildItem: path not found: %s\r\n", target); owsh_set_error("Path not found"); return true; }
    lst = OwFsOwfsEnumIn(inode, entries, 32u, &count);
    if (ow_status_success(lst)) {
      for (i2=0;i2<count && out->count<OWSH_OBJ_MAX;i2++) {
        OwshObj *o=owsh_pipe_add(out, entries[i2].IsDir?"OW.DirectoryInfo":"OW.FileInfo");
        if(o){ owsh_prop_set_str(o,"Name", entries[i2].Name); owsh_prop_set_str(o,"Type", entries[i2].IsDir?"Directory":"File"); owsh_prop_set_int(o,"Inode",(int64_t)entries[i2].Inode); owsh_prop_set_int(o,"SizeBytes",(int64_t)entries[i2].SizeBytes); owsh_prop_set_int(o,"Permissions",(int64_t)entries[i2].Permissions); owsh_prop_set_int(o,"OwnerUid",(int64_t)entries[i2].OwnerUid); owsh_prop_set_int(o,"OwnerGid",(int64_t)entries[i2].OwnerGid); owsh_prop_set_int(o,"Modified",(int64_t)entries[i2].ModifiedTimestamp); owsh_prop_set_int(o,"Created",(int64_t)entries[i2].CreatedTimestamp); owsh_prop_set_str(o,"Path", path); }
      }
      if (out->count==0) { OwshObj *o=owsh_pipe_add(out,"OW.DirectoryInfo"); if(o){ owsh_prop_set_str(o,"Path",path); owsh_prop_set_int(o,"Entries",0); owsh_prop_set_str(o,"Status","Empty"); } }
      if (is_last) owsh_render_table(out);
      return true;
    }
    /* fallback to count-only */
    { uint32_t c2=0; OW_STATUS lst2 = OwFsOwfsListIn(inode,&c2); if(ow_status_success(lst2)){ ow_kprintf("[FS] %s: %u entr%s\r\n", path, c2, c2==1u?"y":"ies"); return true; } }
    ow_kprintf("[OWSH] Get-ChildItem: failed (0x%X)\r\n", (unsigned int)lst); owsh_set_error("Get-ChildItem failed"); return true;
  }
  if (owsh_eqi(cmd,"Write-Output") || owsh_eqi(cmd,"echo")) {
    char val[128]; val[0]='\0';
    if (nt >= 2) {
      if (!owsh_eval_expr((in && in->count>0)?&in->items[0]:(const OwshObj*)0, toks[1], val, sizeof(val))) ow_strncpy(val, toks[1], sizeof(val));
    } else if (in && in->count > 0) { ow_memcpy(out, in, sizeof(*out)); return true; }
    { OwshObj *o=owsh_pipe_add(out,"OW.Object"); if(o) owsh_prop_set_str(o,"Value", val); }
    if (is_last) { if(out->count>0) ow_kprintf("%s\r\n", out->items[0].props[0].sval); out->count=0; }
    return true;
  }
  if (owsh_eqi(cmd,"Write-Host")) {
    uint32_t ti; for (ti=1; ti<nt; ti++) { char v[128]; owsh_eval_expr((in&&in->count>0)?&in->items[0]:(const OwshObj*)0,toks[ti],v,sizeof(v)); ow_kprintf("%s%s", (ti>1)?" ":"", v); } ow_kprintf("\r\n"); return true;
  }
  if (owsh_eqi(cmd,"Write-Warning")) { char v[256]=""; if(nt>=2) owsh_eval_expr((in&&in->count>0)?&in->items[0]:(const OwshObj*)0,toks[1],v,sizeof(v)); ow_kprintf("WARNING: %s\r\n", v); return true; }
  if (owsh_eqi(cmd,"Write-Error")) { char v[256]=""; if(nt>=2) owsh_eval_expr((in&&in->count>0)?&in->items[0]:(const OwshObj*)0,toks[1],v,sizeof(v)); ow_kprintf("ERROR: %s\r\n", v); owsh_set_error(v); return true; }
  if (owsh_eqi(cmd,"Out-Null")) { /* consume pipeline */ return true; }
  if (owsh_eqi(cmd,"New-OWObject")) {
    /* New-OWObject -TypeName X -Property Name=Val,...  (simple) */
    const char *type = "OW.PSCustomObject"; const char *props = (const char*)0; uint32_t ti;
    for (ti=1; ti<nt; ti++) { if (owsh_eqi(toks[ti],"-TypeName") && ti+1<nt) { type=toks[++ti]; continue; } if (owsh_eqi(toks[ti],"-Property") && ti+1<nt) { props=toks[++ti]; continue; } if (!props) props=toks[ti]; }
    { OwshObj *o=owsh_pipe_add(out,type); if(o){ if(props){ char bufp[128]; char *pair; ow_strncpy(bufp,props,sizeof(bufp)); bufp[sizeof(bufp)-1]='\0'; pair=ow_strtok(bufp,","); while(pair){ const char *eqc=ow_strchr(pair,'='); if(eqc){ size_t el=(size_t)(eqc-pair); char k[64]; char v[64]; if(el>=sizeof(k))el=sizeof(k)-1; ow_memcpy(k,pair,el); k[el]='\0'; ow_strncpy(v,eqc+1,sizeof(v)); v[sizeof(v)-1]='\0'; owsh_prop_set_str(o,k,v);} else { owsh_prop_set_str(o,pair,""); } pair=ow_strtok((void*)0,","); } } if(o->prop_count==0) owsh_prop_set_str(o,"TypeName",type); } }
    if (is_last) owsh_render_list(out);
    return true;
  }
  if (owsh_eqi(cmd,"Invoke-Expression")) {
    /* evaluate a string as a command line (OWsh-native) */
    if (nt >= 2) { char expr[256]; owsh_eval_expr((in&&in->count>0)?&in->items[0]:(const OwshObj*)0, toks[1], expr, sizeof(expr)); if (expr[0]) { char linebuf[256]; ow_strncpy(linebuf,expr,sizeof(linebuf)); linebuf[sizeof(linebuf)-1]='\0'; owsh_run_pipeline(linebuf); } }
    return true;
  }
  if (owsh_eqi(cmd,"Get-Date") || owsh_eqi(cmd,"Get-Acpi") || owsh_eqi(cmd,"Get-Vip") || owsh_eqi(cmd,"Get-Fs")) { return false; }
  return false;
}

static bool owsh_run_pipeline(char *line) {
  char *stages[OWSH_STAGE_MAX];
  uint32_t n,i; OwshPipeline pipes[2]; uint32_t cur=0; bool has_pipe=false; char *p;
  if (!line) return false;
  for (p=line; *p; p++) { if (*p=='|') { has_pipe=true; break; } }
  if (!has_pipe) {
    OwshPipeline in,outp; char tmp[512]; char t2[OWSH_TOK_MAX][128]; uint32_t nt2; const char *cmdname;
    ow_strncpy(tmp,line,sizeof(tmp)); tmp[sizeof(tmp)-1]='\0'; owsh_trim(tmp);
    nt2 = owsh_tokenize(tmp,t2,OWSH_TOK_MAX); cmdname = (nt2>0)?owsh_resolve(t2[0]):"";
    if (owsh_eqi(cmdname,"Get-Command")||owsh_eqi(cmdname,"Get-Variable")||owsh_eqi(cmdname,"Set-Variable")) {
      owsh_pipe_init(&in); owsh_pipe_init(&outp);
      if (owsh_exec_stage(line,&in,&outp,true)) { if(outp.count>0) owsh_render_table(&outp); return true; }
    }
    return false;
  }
  n = owsh_split_pipeline(line, stages, OWSH_STAGE_MAX);
  owsh_pipe_init(&pipes[0]); owsh_pipe_init(&pipes[1]);
  for (i=0;i<n;i++) {
    OwshPipeline *inp=&pipes[cur]; OwshPipeline *outp=&pipes[cur^1u]; bool is_last=(i+1u==n);
    if (!owsh_exec_stage(stages[i], inp, outp, is_last)) { ow_kprintf("[OWSH] Pipeline stage not object-aware: %s\r\n", stages[i]); return true; }
    cur ^= 1u;
  }
  if (pipes[cur].count > 0) owsh_render_table(&pipes[cur]);
  return true;
}

/* ------------------------------------------------------------------------- */
/* OWsh language runtime (structured, PowerShell-inspired, no .NET)           */
/* Supports: assignment, if/elseif/else, while, foreach, function, break,     */
/* continue, return, script blocks, and command/pipeline statements.          */
/* ------------------------------------------------------------------------- */
#define OWSH_FN_MAX 8u
#define OWSH_FN_BODY 1024u
#define OWSH_SCRIPT_MAX 2048u

typedef struct { char name[32]; char params[64]; char body[OWSH_FN_BODY]; bool used; } OwshFunc;
static OwshFunc g_OwshFuncs[OWSH_FN_MAX];
static int g_OwshDepth = 0;

typedef struct { bool break_set; bool continue_set; bool return_set; int exit_code; } OwshFlow;

static OwshFunc *owsh_fn_find(const char *name) {
  uint32_t i; for (i=0;i<OWSH_FN_MAX;i++) if (g_OwshFuncs[i].used && owsh_eqi(g_OwshFuncs[i].name,name)) return &g_OwshFuncs[i];
  return (OwshFunc*)0;
}
static void owsh_fn_define(const char *name, const char *params, const char *body) {
  OwshFunc *f = owsh_fn_find(name); uint32_t i;
  if (!f) { for (i=0;i<OWSH_FN_MAX;i++) if (!g_OwshFuncs[i].used) { f=&g_OwshFuncs[i]; break; } }
  if (!f) { ow_kprintf("[OWSH] function table full\r\n"); return; }
  ow_memset(f,0,sizeof(*f)); f->used=true;
  ow_strncpy(f->name,name,sizeof(f->name)); f->name[sizeof(f->name)-1]='\0';
  if (params) { ow_strncpy(f->params,params,sizeof(f->params)); f->params[sizeof(f->params)-1]='\0'; }
  if (body) { ow_strncpy(f->body,body,sizeof(f->body)); f->body[sizeof(f->body)-1]='\0'; }
}

static bool owsh_is_true(const char *v) {
  if (!v) return false;
  while (*v==' '||*v=='\t') v++;
  return !(owsh_eqi(v,"")||owsh_eqi(v,"0")||owsh_eqi(v,"False")||owsh_eqi(v,"$false"));
}

static bool owsh_eval_condition(const char *cond) {
  char buf[256]; char toks[OWSH_TOK_MAX][128]; uint32_t nt; char lhs[128], rhs[128];
  const char *op; OwshObj empty; ow_memset(&empty,0,sizeof(empty));
  ow_strncpy(buf, cond, sizeof(buf)); buf[sizeof(buf)-1]='\0'; owsh_trim(buf);
  if (buf[0]=='(') { size_t L=ow_strlen(buf); if (L>1 && buf[L-1]==')') { buf[L-1]='\0'; shell_memmove_bytes(buf, buf+1, ow_strlen(buf+1)+1); owsh_trim(buf);} }
  nt = owsh_tokenize(buf, toks, OWSH_TOK_MAX);
  if (nt == 0) return false;
  if (nt == 1) { owsh_eval_expr(&empty, toks[0], lhs, sizeof(lhs)); return owsh_is_true(lhs); }
  owsh_eval_expr(&empty, toks[0], lhs, sizeof(lhs));
  op = toks[1];
  if (nt >= 3) owsh_eval_expr(&empty, toks[2], rhs, sizeof(rhs)); else rhs[0]='\0';
  if (owsh_eqi(op,"-eq")) return owsh_eqi(lhs,rhs);
  if (owsh_eqi(op,"-ne")) return !owsh_eqi(lhs,rhs);
  if (owsh_eqi(op,"-gt")) return (int64_t)ow_atoi(lhs) > (int64_t)ow_atoi(rhs);
  if (owsh_eqi(op,"-lt")) return (int64_t)ow_atoi(lhs) < (int64_t)ow_atoi(rhs);
  if (owsh_eqi(op,"-ge")) return (int64_t)ow_atoi(lhs) >= (int64_t)ow_atoi(rhs);
  if (owsh_eqi(op,"-le")) return (int64_t)ow_atoi(lhs) <= (int64_t)ow_atoi(rhs);
  if (owsh_eqi(op,"-like")) { OwshObj o; ow_memset(&o,0,sizeof(o)); owsh_prop_set_str(&o,"L",lhs); return owsh_obj_where_match(&o,"L","-like",rhs); }
  return owsh_is_true(lhs);
}

static const char *owsh_find_block(const char *p, char *block, size_t cap) {
  int depth=0; size_t n=0; bool started=false;
  if (cap) block[0]='\0';
  while (*p) {
    if (*p=='{') { depth++; if (started && n+1<cap) block[n++]=*p; started=true; p++; continue; }
    if (*p=='}') { depth--; if (depth==0) { if (cap) block[n]='\0'; return p+1; } if (n+1<cap) block[n++]=*p; p++; continue; }
    if (started && n+1<cap) block[n++]=*p;
    p++;
  }
  if (cap) block[n]='\0';
  return p;
}

static int owsh_exec_line(char *line, OwshFlow *flow); /* fwd */

static void owsh_exec_script(const char *script, OwshFlow *flow) {
  char buf[OWSH_SCRIPT_MAX]; const char *p; char stmt[512];
  if (!script || !flow) return;
  if (++g_OwshDepth > 8) { ow_kprintf("[OWSH] script nesting too deep\r\n"); g_OwshDepth--; return; }
  ow_strncpy(buf, script, sizeof(buf)); buf[sizeof(buf)-1]='\0';
  p = buf;
  while (*p) {
    size_t i=0; int brace=0; char quote=0;
    while (*p==' '||*p=='\t'||*p=='\r'||*p=='\n'||*p==';') p++;
    if (*p=='\0') break;
    while (*p && i+1<sizeof(stmt)) {
      if (quote) { if (*p==quote) quote=0; stmt[i++]=*p++; continue; }
      if (*p=='"'||*p=='\'') { quote=*p; stmt[i++]=*p++; continue; }
      if (*p=='{') brace++;
      if (*p=='}') { if (brace>0) brace--; }
      if ((brace==0) && (*p==';' || *p=='\n')) { p++; break; }
      stmt[i++]=*p++;
    }
    stmt[i]='\0'; owsh_trim(stmt);
    if (stmt[0]=='\0') continue;
    owsh_exec_line(stmt, flow);
    if (flow->break_set || flow->continue_set || flow->return_set) break;
  }
  g_OwshDepth--;
}


static int owsh_exec_line(char *line, OwshFlow *flow) {
  char buf[512]; char toks[OWSH_TOK_MAX][128]; uint32_t nt;
  if (!line || !flow) return 0;
  ow_strncpy(buf,line,sizeof(buf)); buf[sizeof(buf)-1]='\0'; owsh_trim(buf);
  if (buf[0]=='\0' || (buf[0]=='#')) return 0;

  if (buf[0]=='$') {
    const char *eq = ow_strchr(buf,'='); const char *sp = ow_strchr(buf,' ');
    if (eq && (!sp || eq < sp || buf[1]!=' ')) {
      char vname[64]; size_t nlen=0; const char *vn=buf+1; const char *valp=eq+1;
      while (*vn==' '||*vn=='\t') vn++;
      while (*vn && *vn!=' ' && *vn!='\t' && *vn!='=' && nlen+1<sizeof(vname)) vname[nlen++]=*vn++;
      vname[nlen]='\0';
      while (*valp==' '||*valp=='\t') valp++;
      if (nlen>0) { char vbuf[256]; size_t L=ow_strlen(valp); if(L>=sizeof(vbuf))L=sizeof(vbuf)-1; ow_memcpy(vbuf,valp,L); vbuf[L]='\0'; while(L>0&&(vbuf[L-1]==' '||vbuf[L-1]=='\t'||vbuf[L-1]=='\r'||vbuf[L-1]=='\n')){vbuf[L-1]='\0';L--;} owsh_var_set(vname,vbuf); return 0; }
    }
  }

  nt = owsh_tokenize(buf, toks, OWSH_TOK_MAX);
  if (nt==0) return 0;
  if (owsh_eqi(toks[0],"break")) { flow->break_set=true; return 0; }
  if (owsh_eqi(toks[0],"continue")) { flow->continue_set=true; return 0; }
  if (owsh_eqi(toks[0],"return")) { flow->return_set=true; if (nt>=2) flow->exit_code=(int)ow_atoi(toks[1]); return 0; }

  if (owsh_eqi(toks[0],"if")) {
    const char *pcur = buf + 2; char cond[256]; char block[OWSH_FN_BODY]; bool taken=false;
    while (*pcur==' '||*pcur=='\t') pcur++;
    if (*pcur=='(') { const char *e=pcur; int d=0; while(*e){ if(*e=='(')d++; else if(*e==')'){d--; if(d==0){e++; break;}} e++; } { size_t L=(size_t)(e-pcur); if(L>=sizeof(cond))L=sizeof(cond)-1; ow_memcpy(cond,pcur,L); cond[L]='\0'; pcur=e; } }
    else { size_t L=0; while(*pcur && *pcur!='{' && L+1<sizeof(cond)) cond[L++]=*pcur++; cond[L]='\0'; }
    while (*pcur && *pcur!='{') pcur++;
    pcur = owsh_find_block(pcur, block, sizeof(block));
    if (owsh_eval_condition(cond)) { owsh_exec_script(block, flow); taken=true; }
    while (*pcur && !taken && !flow->return_set) {
      while (*pcur==' '||*pcur=='\t'||*pcur=='\r'||*pcur=='\n') pcur++;
      if ((pcur[0]=='e'||pcur[0]=='E')&&(pcur[1]=='l'||pcur[1]=='L')&&(pcur[2]=='s'||pcur[2]=='S')&&(pcur[3]=='e'||pcur[3]=='E')&&(pcur[4]=='i'||pcur[4]=='I')&&(pcur[5]=='f'||pcur[5]=='F')) {
        pcur += 6; while (*pcur==' '||*pcur=='\t') pcur++;
        if (*pcur=='(') { const char *e=pcur; int d=0; while(*e){ if(*e=='(')d++; else if(*e==')'){d--; if(d==0){e++; break;}} e++; } { size_t L=(size_t)(e-pcur); if(L>=sizeof(cond))L=sizeof(cond)-1; ow_memcpy(cond,pcur,L); cond[L]='\0'; pcur=e; } }
        else { size_t L=0; while(*pcur && *pcur!='{' && L+1<sizeof(cond)) cond[L++]=*pcur++; cond[L]='\0'; }
        while (*pcur && *pcur!='{') pcur++;
        pcur = owsh_find_block(pcur, block, sizeof(block));
        if (owsh_eval_condition(cond)) { owsh_exec_script(block, flow); taken=true; }
      } else if ((pcur[0]=='e'||pcur[0]=='E')&&(pcur[1]=='l'||pcur[1]=='L')&&(pcur[2]=='s'||pcur[2]=='S')&&(pcur[3]=='e'||pcur[3]=='E')&&(pcur[4]==' '||pcur[4]=='\t'||pcur[4]=='{'||pcur[4]=='\r'||pcur[4]=='\n'||pcur[4]=='\0')) {
        pcur += 4; while (*pcur && *pcur!='{') pcur++; pcur = owsh_find_block(pcur, block, sizeof(block));
        if (!taken) { owsh_exec_script(block, flow); taken=true; }
        break;
      } else break;
    }
    return 0;
  }

  if (owsh_eqi(toks[0],"do")) {
    const char *pcur = buf + 2; char block[OWSH_FN_BODY]; char cond[256]=""; int guard=0;
    while (*pcur && *pcur!='{') pcur++;
    pcur = owsh_find_block(pcur, block, sizeof(block));
    while (*pcur==' '||*pcur=='\t'||*pcur=='\r'||*pcur=='\n') pcur++;
    if ((pcur[0]=='w'||pcur[0]=='W')&&(pcur[1]=='h'||pcur[1]=='H')) {
      pcur += 5; while (*pcur==' '||*pcur=='\t') pcur++;
      if (*pcur=='(') { const char *e=pcur; int d=0; while(*e){ if(*e=='(')d++; else if(*e==')'){d--; if(d==0){e++; break;}} e++; } { size_t L=(size_t)(e-pcur); if(L>=sizeof(cond))L=sizeof(cond)-1; ow_memcpy(cond,pcur,L); cond[L]='\0'; } }
    }
    do { OwshFlow inner=*flow; inner.break_set=false; inner.continue_set=false; owsh_exec_script(block,&inner); if(inner.return_set){*flow=inner; break;} if(inner.break_set) break; guard++; } while (guard < 256 && owsh_eval_condition(cond));
    flow->break_set=false; flow->continue_set=false;
    return 0;
  }

  if (owsh_eqi(toks[0],"while")) {
    const char *pcur = buf + 5; char cond[256]; char block[OWSH_FN_BODY];
    while (*pcur==' '||*pcur=='\t') pcur++;
    if (*pcur=='(') { const char *e=pcur; int d=0; while(*e){ if(*e=='(')d++; else if(*e==')'){d--; if(d==0){e++; break;}} e++; } { size_t L=(size_t)(e-pcur); if(L>=sizeof(cond))L=sizeof(cond)-1; ow_memcpy(cond,pcur,L); cond[L]='\0'; pcur=e; } }
    else { size_t L=0; while(*pcur && *pcur!='{' && L+1<sizeof(cond)) cond[L++]=*pcur++; cond[L]='\0'; }
    while (*pcur && *pcur!='{') pcur++;
    owsh_find_block(pcur, block, sizeof(block));
    { int guard=0; while (owsh_eval_condition(cond) && guard++ < 256 && !flow->return_set && !flow->break_set) { OwshFlow inner=*flow; inner.break_set=false; inner.continue_set=false; owsh_exec_script(block,&inner); if (inner.return_set){*flow=inner; break;} if (inner.break_set) break; } }
    flow->break_set=false; flow->continue_set=false;
    return 0;
  }

  if (owsh_eqi(toks[0],"foreach")) {
    const char *pcur = buf + 7; char var[64]; char list[256]; char block[OWSH_FN_BODY]; char *item;
    while (*pcur==' '||*pcur=='\t'||*pcur=='(') pcur++;
    if (*pcur=='$') pcur++;
    { size_t n=0; while(*pcur && *pcur!=' ' && *pcur!='\t' && n+1<sizeof(var)) var[n++]=*pcur++; var[n]='\0'; }
    while (*pcur==' '||*pcur=='\t') pcur++;
    if ((pcur[0]=='i'||pcur[0]=='I')&&(pcur[1]=='n'||pcur[1]=='N')&&(pcur[2]==' '||pcur[2]=='\t')) pcur+=2;
    while (*pcur==' '||*pcur=='\t') pcur++;
    { size_t n=0; while(*pcur && *pcur!=')' && *pcur!='{' && n+1<sizeof(list)) list[n++]=*pcur++; list[n]='\0'; }
    while (*pcur && *pcur!='{') pcur++;
    owsh_find_block(pcur, block, sizeof(block));
    item = ow_strtok(list, ",");
    while (item) { char it[128]; ow_strncpy(it,item,sizeof(it)); it[sizeof(it)-1]='\0'; owsh_trim(it); owsh_var_set(var,it); { OwshFlow inner=*flow; inner.break_set=false; inner.continue_set=false; owsh_exec_script(block,&inner); if(inner.return_set){*flow=inner; break;} if(inner.break_set) break; } item = ow_strtok((void*)0,","); }
    flow->break_set=false; flow->continue_set=false;
    return 0;
  }

  if (owsh_eqi(toks[0],"switch")) {
    /* switch ($val) { a { ... } b { ... } default { ... } } */
    const char *pcur = buf + 6; char sval[128]=""; char block[OWSH_FN_BODY]; char sbuf[256];
    while (*pcur==' '||*pcur=='\t') pcur++;
    if (*pcur=='(') { const char *e=pcur; int d=0; while(*e){ if(*e=='(')d++; else if(*e==')'){d--; if(d==0){e++; break;}} e++; } { size_t L=(size_t)(e-pcur-1); char inner[128]; if(L>=sizeof(inner))L=sizeof(inner)-1; ow_memcpy(inner,pcur+1,L); inner[L]='\0'; { OwshObj empty; ow_memset(&empty,0,sizeof(empty)); owsh_eval_expr(&empty,inner,sval,sizeof(sval)); } pcur=e; } }
    while (*pcur && *pcur!='{') pcur++;
    pcur = owsh_find_block(pcur, sbuf, sizeof(sbuf)); /* outer switch block */
    { const char *sp=sbuf; bool matched=false;
      while (*sp) {
        char pat[64]; size_t n=0;
        while (*sp==' '||*sp=='\t'||*sp=='\r'||*sp=='\n') sp++;
        if (*sp=='\0') break;
        if (*sp=='}') break;
        while (*sp && *sp!=' ' && *sp!='\t' && *sp!='{' && *sp!='\r' && *sp!='\n' && n+1<sizeof(pat)) pat[n++]=*sp++;
        pat[n]='\0';
        while (*sp && *sp!='{') sp++;
        sp = owsh_find_block(sp, block, sizeof(block));
        if (owsh_eqi(pat,"default") || owsh_eqi(pat,sval) || owsh_eqi(pat,"*")) { if(!matched || owsh_eqi(pat,"default")) { owsh_exec_script(block, flow); matched=true; } }
      }
    }
    return 0;
  }

  if (owsh_eqi(toks[0],"function")) {
    const char *name = (nt>=2)?toks[1]:""; const char *pcur = ow_strchr(buf,'{'); char params[64]=""; char block[OWSH_FN_BODY];
    const char *par = ow_strchr(buf,'('); if (par && (!pcur || par < pcur)) { const char *e=ow_strchr(par,')'); if(e){ size_t L=(size_t)(e-(par+1)); if(L>=sizeof(params))L=sizeof(params)-1; ow_memcpy(params,par+1,L); params[L]='\0'; } }
    if (pcur) { owsh_find_block(pcur, block, sizeof(block)); if (name[0]) { owsh_fn_define(name, params, block); ow_kprintf("[OWSH] function %s defined\r\n", name); } }
    return 0;
  }

  { OwshFunc *fn = owsh_fn_find(toks[0]); if (fn) { OwshFlow inner; ow_memset(&inner,0,sizeof(inner)); if (nt>=2) owsh_var_set("args", toks[1]); owsh_exec_script(fn->body, &inner); if (inner.return_set) flow->return_set=true; return inner.exit_code; } }

  /* pipeline / command */
  {
    char linebuf[512]; bool has_pipe=false; char *pp;
    ow_strncpy(linebuf, buf, sizeof(linebuf)); linebuf[sizeof(linebuf)-1]='\0';
    for (pp=linebuf; *pp; pp++) { if (*pp=='|') { has_pipe=true; break; } }
    if (has_pipe) { char pipebuf[512]; ow_strncpy(pipebuf, linebuf, sizeof(pipebuf)); pipebuf[sizeof(pipebuf)-1]='\0'; if (owsh_run_pipeline(pipebuf)) return 0; }
    else {
      OwshPipeline in,outp; char tmp[512]; char t2[OWSH_TOK_MAX][128]; uint32_t nt2; const char *cmdname;
      ow_strncpy(tmp,linebuf,sizeof(tmp)); tmp[sizeof(tmp)-1]='\0'; owsh_trim(tmp);
      nt2 = owsh_tokenize(tmp,t2,OWSH_TOK_MAX); cmdname = (nt2>0)?owsh_resolve(t2[0]):"";
      if (owsh_eqi(cmdname,"Get-Command")||owsh_eqi(cmdname,"Get-Variable")||owsh_eqi(cmdname,"Set-Variable")||owsh_eqi(cmdname,"Write-Output")) {
        owsh_pipe_init(&in); owsh_pipe_init(&outp);
        if (owsh_exec_stage(linebuf,&in,&outp,true)) { if(outp.count>0) owsh_render_table(&outp); return 0; }
      }
      return -1; /* use legacy */
    }
  }
  return 0;
}

static bool owsh_try_lang_runtime(char *line) {
  char buf[OWSH_SCRIPT_MAX]; char toks[OWSH_TOK_MAX][128]; uint32_t nt; OwshFlow flow; int r;
  if (!line) return false;
  ow_strncpy(buf,line,sizeof(buf)); buf[sizeof(buf)-1]='\0'; owsh_trim(buf);
  if (buf[0]=='\0') return false;
  nt = owsh_tokenize(buf,toks,OWSH_TOK_MAX);
  if (nt==0) return false;
  if (owsh_eqi(toks[0],"if")||owsh_eqi(toks[0],"while")||owsh_eqi(toks[0],"foreach")||owsh_eqi(toks[0],"function")||owsh_eqi(toks[0],"return")||owsh_eqi(toks[0],"break")||owsh_eqi(toks[0],"continue") || ow_strchr(buf,'{')!=0) {
    ow_memset(&flow,0,sizeof(flow));
    owsh_exec_script(buf, &flow);
    return true;
  }
  if (owsh_fn_find(toks[0])) { ow_memset(&flow,0,sizeof(flow)); owsh_exec_line(buf,&flow); return true; }
  ow_memset(&flow,0,sizeof(flow)); r = owsh_exec_line(buf,&flow); if (r == -1) return false; return false;
}

OW_STATUS OwShellRun(void) {
  g_ShellRunning = true;
  g_AutoIdx = 0;

  OwShellPrintBanner();
  OwShellPrintHelp();

  while (g_ShellRunning) {
    /* Kernel auto-init: at full-feature runlevels the init script
     * ("ow-krnl> ..." echoed straight from source) runs the boot
     * diagnostics themselves. Recovery levels skip it and drop
     * straight to the interactive prompt. */
    if (g_AutoIdx < k_InitScriptCount) {
      int full = OwRunlevelRequires(OW_RUNLVL_F_VFS) &&
                 OwRunlevelRequires(OW_RUNLVL_F_VIP) &&
                 OwRunlevelRequires(OW_RUNLVL_F_NETWORK);
      if (!full) {
        g_AutoIdx = k_InitScriptCount;
        continue;
      }
      ow_kprintf("PS OW:%s> %s\r\n", g_CwdPath, k_InitScript[g_AutoIdx]);
      if (ow_strlen(k_InitScript[g_AutoIdx]) < sizeof(g_CmdLine)) {
        ow_memcpy(g_CmdLine, k_InitScript[g_AutoIdx],
                  ow_strlen(k_InitScript[g_AutoIdx]) + 1);
      }
      g_AutoIdx++;
    } else {
      ow_kprintf("PS OW:%s> ", g_CwdPath);
      OwHalVgaFlushLine();
      shell_read_line();
    }

    if (ow_strlen(g_CmdLine) == 0)
      continue;

    {
      char *cmd;
      /* OWsh language/runtime: blocks, assignment, control flow, functions (single-line/semicolon form) */
      if (g_CmdLine[0] == '$') {
        const char *eq = ow_strchr(g_CmdLine, '=');
        if (eq) {
          char vname[64]; size_t nlen = 0; const char *vn = g_CmdLine + 1; const char *valp = eq + 1;
          while (*vn == ' ' || *vn == '\t') vn++;
          while (*vn && *vn != ' ' && *vn != '\t' && *vn != '=' && nlen + 1 < sizeof(vname)) vname[nlen++] = *vn++;
          vname[nlen] = '\0';
          while (*valp == ' ' || *valp == '\t') valp++;
          { char vbuf[256]; size_t L = ow_strlen(valp); if (L>=sizeof(vbuf)) L=sizeof(vbuf)-1; ow_memcpy(vbuf,valp,L); vbuf[L]='\0'; while (L>0 && (vbuf[L-1]==' '||vbuf[L-1]=='\t'||vbuf[L-1]=='\r'||vbuf[L-1]=='\n')) { vbuf[L-1]='\0'; L--; }
            if (nlen > 0) { owsh_var_set(vname, vbuf); ow_kprintf("[OWSH] %s = %s\r\n", vname, vbuf); continue; } }
        }
      }
      /* Structured language runtime (if/while/foreach/function/blocks) */
      if (owsh_try_lang_runtime(g_CmdLine)) continue;
      /* Pipeline path: if the line contains '|', run the object pipeline engine. */
      {
        bool has_pipe = false;
        const char *pp;
        for (pp = g_CmdLine; *pp; pp++) { if (*pp == '|') { has_pipe = true; break; } }
        if (has_pipe) {
          char pipebuf[512];
          ow_strncpy(pipebuf, g_CmdLine, sizeof(pipebuf));
          pipebuf[sizeof(pipebuf) - 1] = '\0';
          if (owsh_run_pipeline(pipebuf)) continue;
          /* if not handled, fall through to legacy (shouldn't happen) */
        }
      }

      cmd = ow_strtok(g_CmdLine, " ");
      if (!cmd)
        continue;

      /* OWsh PowerShell-style aliases (canonical dispatch remains below).
       * Everything is an object: Verb-Noun names are first-class. */
      if (ow_strcmp(cmd, "Get-Help") == 0 || ow_strcmp(cmd, "?") == 0) cmd = "help";
      else if (ow_strcmp(cmd, "Get-Status") == 0 || ow_strcmp(cmd, "Show-Status") == 0) cmd = "status";
      else if (ow_strcmp(cmd, "Get-Location") == 0 || ow_strcmp(cmd, "gl") == 0 || ow_strcmp(cmd, "pwd") == 0) cmd = "pwd";
      else if (ow_strcmp(cmd, "Set-Location") == 0 || ow_strcmp(cmd, "sl") == 0 || ow_strcmp(cmd, "chdir") == 0) cmd = "cd";
      else if (ow_strcmp(cmd, "Get-ChildItem") == 0 || ow_strcmp(cmd, "gci") == 0 || ow_strcmp(cmd, "ls") == 0 || ow_strcmp(cmd, "dir") == 0) cmd = "ls";
      else if (ow_strcmp(cmd, "Get-Content") == 0 || ow_strcmp(cmd, "gc") == 0 || ow_strcmp(cmd, "cat") == 0 || ow_strcmp(cmd, "type") == 0) cmd = "read";
      else if (ow_strcmp(cmd, "Set-Content") == 0 || ow_strcmp(cmd, "sc") == 0) cmd = "write";
      else if (ow_strcmp(cmd, "New-Item") == 0 || ow_strcmp(cmd, "ni") == 0) cmd = "fs";
      else if (ow_strcmp(cmd, "Get-Date") == 0) cmd = "date";
      else if (ow_strcmp(cmd, "Clear-Host") == 0 || ow_strcmp(cmd, "cls") == 0 || ow_strcmp(cmd, "clear") == 0) cmd = "clear";
      else if (ow_strcmp(cmd, "Get-Runlevel") == 0) cmd = "runlevel";
      else if (ow_strcmp(cmd, "Get-Acpi") == 0) cmd = "acpi";
      else if (ow_strcmp(cmd, "Stop-Computer") == 0 || ow_strcmp(cmd, "shutdown") == 0 || ow_strcmp(cmd, "poweroff") == 0) cmd = "shutdown";
      else if (ow_strcmp(cmd, "Restart-Computer") == 0 || ow_strcmp(cmd, "reboot") == 0) cmd = "reboot";
      else if (ow_strcmp(cmd, "Invoke-Trap") == 0) cmd = "trap";
      else if (ow_strcmp(cmd, "Get-Vip") == 0) cmd = "vip";
      else if (ow_strcmp(cmd, "Get-Volume") == 0 || ow_strcmp(cmd, "Get-Fs") == 0) cmd = "fs";
      else if (ow_strcmp(cmd, "Resolve-Char") == 0 || ow_strcmp(cmd, "Get-Char") == 0) cmd = "char";
      else if (ow_strcmp(cmd, "Find-String") == 0 || ow_strcmp(cmd, "Select-String") == 0) cmd = "regex";
      else if (ow_strcmp(cmd, "Get-Money") == 0 || ow_strcmp(cmd, "Format-Money") == 0) cmd = "money";
      else if (ow_strcmp(cmd, "Get-Hostname") == 0 || ow_strcmp(cmd, "Set-Hostname") == 0) cmd = "hostname";
      else if (ow_strcmp(cmd, "Exit-Shell") == 0 || ow_strcmp(cmd, "quit") == 0) cmd = "exit";

      if (ow_strcmp(cmd, "help") == 0) {
        OwShellPrintHelp();
      } else if (ow_strcmp(cmd, "clear") == 0) {
        /* Clear screen (ANSI) + home; keep prompt pwsh-style. */
        ow_kprintf("\x1b[2J\x1b[H");
      } else if (ow_strcmp(cmd, "exit") == 0) {
        ow_kprintf("[SHUTDOWN] Exiting...\r\n");
        g_ShellRunning = false;
      } else if (ow_strcmp(cmd, "status") == 0) {
        uint64_t fwb = OwMemFirmwareBytes();
        ow_kprintf("--- SYSTEM STATUS ---\r\n");
        ow_kprintf("Memory (kernel pool): %u / %u pages used (%u MiB 4-KiB "
                   "arena)\r\n",
                   OwMemPagesUsed(), OwMemPagesTotal(),
                   (unsigned)(((uint64_t)OwMemPagesTotal() * OW_PAGE_SIZE) /
                              (1024ULL * 1024ULL)));
        if (fwb != 0u) {
          ow_kprintf("Memory (firmware):    %llu MiB reported by the "
                     "bootloader (%u 4-KiB pages, not managed)\r\n",
                     (unsigned long long)(fwb / (1024ULL * 1024ULL)),
                     OwMemFirmwarePages());
        } else {
          ow_kprintf("Memory (firmware):    unknown (no bootloader memory "
                     "map)\r\n");
        }
        ow_kprintf("VFS Primary:   %s (OWFS)\r\n",
                   OwVfsIsPrimaryMounted() ? "MOUNTED" : "NOT MOUNTED");
        ow_kprintf("VFS Secure:    %s (USFS)\r\n",
                   OwVfsIsSecureMounted() ? "MOUNTED" : "NOT MOUNTED");
        ow_kprintf("CWD:           %s\r\n", g_CwdPath);
      } else if (ow_strcmp(cmd, "pwd") == 0 || ow_strcmp(cmd, "cwd") == 0) {
        ow_kprintf("%s\r\n", g_CwdPath);
      } else if (ow_strcmp(cmd, "ls") == 0 || ow_strcmp(cmd, "dir") == 0) {
        /* Optional directory argument: `ls` lists the CWD, `ls <dir>` lists the
         * named directory.  The argument used to be parsed and then ignored, so
         * `ls /missing` silently printed the CWD; now it resolves the path and
         * reports a miss instead. */
        char *target = ow_strtok((void *)0, " ");
        uint32_t inode = g_CwdInode;
        char path[sizeof(g_CwdPath)];
        ow_strncpy(path, g_CwdPath, sizeof(path));
        path[sizeof(path) - 1] = '\0';
        if (target &&
            !shell_resolve_path(g_CwdInode, g_CwdPath, target, &inode, path,
                                sizeof(path))) {
          ow_kprintf("[FS] ls '%s': no such directory\r\n", target);
        } else {
          uint32_t count = 0;
          OW_STATUS lst = OwFsOwfsListIn(inode, &count);
          if (ow_status_success(lst)) {
            ow_kprintf("[FS] %s: %u entr%s\r\n", path, count,
                       count == 1u ? "y" : "ies");
          } else {
            ow_kprintf("[FS] ls %s: FAILED (code 0x%X)\r\n", path,
                       (unsigned int)lst);
          }
        }
      } else if (ow_strcmp(cmd, "cd") == 0) {
        char *target = ow_strtok((void *)0, " ");
        if (!target) {
          ow_kprintf("%s\r\n", g_CwdPath);
        } else if (shell_cd_apply(target)) {
          ow_kprintf("[FS] cd: %s\r\n", g_CwdPath);
        } else {
          ow_kprintf("[FS] cd: '%s': no such directory\r\n", target);
        }
      } else if (ow_strcmp(cmd, "runlevel") == 0) {
        char *sub = ow_strtok((void *)0, " ");
        const OW_RUNLEVEL_DEF *rl = OwRunlevelCurrent();
        if (!sub || ow_strcmp(sub, "status") == 0) {
          if (rl) {
            ow_kprintf("[RUNLVL] current=%d (%s) target=%d transitions=%u\r\n",
                       rl->Level, rl->Name, OwRunlevelGetTarget(),
                       OwRunlevelTransitions());
            ow_kprintf("[RUNLVL] config: verbosity=%u watchdogMs=%u heapKB=%u "
                       "maxHandles=%u\r\n",
                       rl->LogVerbosity, rl->WatchdogMs, rl->HeapBudgetKB,
                       rl->MaxHandles);
          }
          OwRunlevelPrintFeatures();
        } else if (ow_strcmp(sub, "list") == 0) {
          OwRunlevelPrintTable();
        } else if (ow_strcmp(sub, "features") == 0) {
          OwRunlevelPrintFeatures();
        } else if (ow_strcmp(sub, "set") == 0) {
          char *n = ow_strtok((void *)0, " ");
          int32_t level;
          OW_STATUS rst;
          if (!n) {
            ow_kprintf("Usage: runlevel set <-6..6>\r\n");
            continue;
          }
          level = (int32_t)ow_atoi(n);
          rst = OwRunlevelSet(level);
          ow_kprintf("[RUNLVL] set %d: %s\r\n", level,
                     ow_status_success(rst) ? "accepted" : "rejected");
        } else {
          ow_kprintf("Usage: runlevel [status|list|features|set <level>]\r\n");
        }
      } else if (ow_strcmp(cmd, "alloc") == 0) {
        char *size_str = ow_strtok((void *)0, " ");
        uint64_t size;
        uint64_t want;
        uint32_t pages;
        uint32_t used;
        uint32_t total;
        uint32_t free_pages;
        uint64_t addr;
        if (!size_str) {
          ow_kprintf("Usage: alloc <bytes>\r\n");
          continue;
        }
        size = ow_strtoull(size_str, (void *)0, 10);
        if (size == 0u) {
          ow_kprintf("[FAIL] alloc: size must be greater than zero\r\n");
          continue;
        }
        /* Rounding up adds (OW_PAGE_SIZE - 1).  Reject sizes where that would
         * wrap before computing the page count: for a near-UINT64_MAX request
         * `size + 4095` wraps to a tiny value, `want` becomes zero, and the
         * allocator reports a bogus zero-page "frame allocator refused" instead
         * of the honest "too large". */
        if (size > (uint64_t)-1 - (uint64_t)(OW_PAGE_SIZE - 1u)) {
          ow_kprintf("[FAIL] alloc %llu bytes: request is too large to size\r\n",
                     (unsigned long long)size);
          continue;
        }
        /* The shell runs at Ring 0, so it takes frames straight from the
         * kernel's own frame arena.  It deliberately does NOT go through
         * OW_SYS_ALLOC: that syscall allocates a private page inside a CPL3
         * process's address space and has no meaning for a caller with no
         * process (which is why every `alloc` used to be rejected). */
        want = (size + (OW_PAGE_SIZE - 1u)) / OW_PAGE_SIZE;
        used = OwMemPagesUsed();
        total = OwMemPagesTotal();
        free_pages = (used < total) ? (total - used) : 0u;
        if (want > (uint64_t)total || want > (uint64_t)free_pages) {
          ow_kprintf("[FAIL] alloc %llu bytes (%llu page(s)): kernel pool "
                     "exhausted (%u of %u 4-KiB pages free)\r\n",
                     (unsigned long long)size, (unsigned long long)want,
                     free_pages, total);
          continue;
        }
        pages = (uint32_t)want;
        addr = OwMemAllocatePages(pages);
        if (addr == 0u) {
          ow_kprintf("[FAIL] alloc %llu bytes (%u page(s)): frame allocator "
                     "refused the request\r\n",
                     (unsigned long long)size, pages);
        } else {
          ow_kprintf("[OK] Allocated %u page(s) (%llu bytes) at 0x%llX; pool "
                     "%u/%u pages used\r\n",
                     pages, (unsigned long long)size,
                     (unsigned long long)addr, OwMemPagesUsed(),
                     OwMemPagesTotal());
        }
      } else if (ow_strcmp(cmd, "load") == 0) {
        char *path = ow_strtok((void *)0, " ");
        char *tier_str = ow_strtok((void *)0, " ");
        uint32_t tier;
        if (!path || !tier_str) {
          ow_kprintf("Usage: load <path> <tier>\r\n");
          continue;
        }
        tier = ow_atoi(tier_str);
        if (tier < 1 || tier > 3) {
          ow_kprintf("Error: Tier must be 1, 2, or 3.\r\n");
          continue;
        }
        if (ow_status_success(
                OwSentinelValidateDriver(path, (OW_DRIVER_TIER)tier))) {
          ow_kprintf("[OK] Driver '%s' loaded into Tier %u.\r\n", path, tier);
        } else {
          OwDiagBanHammer(OW_B_TIER_EXTENSION_VIOLATION, "fltrmgr",
                          "Unauthorized driver");
        }
      } else if (ow_strcmp(cmd, "write") == 0) {
        char *name = ow_strtok((void *)0, " ");
        char *text = shell_tail_after(name);
        OW_STATUS cs;
        if (!name || !text) {
          ow_kprintf("Usage: write <name> <text>\r\n");
          continue;
        }
        if (!OwSuperUnicodeScssNameSafe((const uint8_t *)name,
                                        ow_strlen(name))) {
          ow_kprintf("[ERROR] name refused by SCSS identifier policy\r\n");
          continue;
        }
        cs = OwVfsCreateFile(name, 0);
        if (ow_status_success(cs) || cs == OW_ERR_ALREADY_EXISTS) {
          if (ow_status_success(OwVfsWriteFile(name, (const uint8_t *)text,
                                               (uint32_t)ow_strlen(text)))) {
            ow_kprintf("[OK] Written to '%s'.\r\n", name);
          } else {
            ow_kprintf("[ERROR] Write failed.\r\n");
          }
        } else {
          ow_kprintf("[ERROR] Create failed (code 0x%X).\r\n",
                     (unsigned int)cs);
        }
      } else if (ow_strcmp(cmd, "read") == 0) {
        char *name = ow_strtok((void *)0, " ");
        uint8_t buf[1024];
        uint32_t n;
        if (!name) {
          ow_kprintf("Usage: read <name>\r\n");
          continue;
        }
        ow_memset(buf, 0, sizeof(buf));
        n = OwVfsReadFile(name, buf, sizeof(buf) - 1);
        if (n > 0) {
          ow_kprintf("[OK] Read %u bytes:\r\n", n);
          ow_kprintf("---\r\n%s\r\n---\r\n", (char *)buf);
        } else {
          ow_kprintf("[ERROR] Read failed (missing or empty file).\r\n");
        }
      } else if (ow_strcmp(cmd, "route") == 0) {
        char *addr_str = ow_strtok((void *)0, " ");
        uint64_t addr;
        uint32_t iface = 0;
        uint64_t next_hop = 0;
        if (!addr_str) {
          ow_kprintf("Usage: route <44bit_hex>\r\n");
          continue;
        }
        addr = ow_strtoull(addr_str, (void *)0, 16);
        if (ow_status_success(OwNetLookupRoute(addr, &iface, &next_hop))) {
          ow_kprintf("[ROUTE] Interface: %u, NextHop: 0x%llX\r\n", iface,
                     (unsigned long long)next_hop);
        } else {
          ow_kprintf("[ROUTE] No match for 0x%llX\r\n",
                     (unsigned long long)addr);
        }
      } else if (ow_strcmp(cmd, "sucs") == 0) {
        char *arg = ow_strtok((void *)0, " ");
        int mode;
        if (!arg || ow_strcmp(arg, "status") == 0) {
          ow_kprintf("[SUCS] active=%s pending=%s reboot=%u changes=%u\r\n",
                     OwSucsActiveMode() == 0
                         ? "BASE"
                         : (OwSucsActiveMode() == 1 ? "EXTENDED" : "?"),
                     OwSucsPendingMode() == 0
                         ? "BASE"
                         : (OwSucsPendingMode() == 1 ? "EXTENDED" : "?"),
                     OwSucsIsRebootRequired() ? 1 : 0, OwSucsModeChangeCount());
        } else if (ow_strcmp(arg, "base") == 0) {
          mode = OwSucsRequestModeSwitch(0);
          ow_kprintf("[SUCS] request: %s\r\n",
                     mode == 3 ? "staged, reboot required (or 'sucs commit')"
                               : mode == 2 ? "already active"
                                           : mode == 1 ? "invalid mode"
                                                       : "error");
        } else if (ow_strcmp(arg, "ext") == 0) {
          mode = OwSucsRequestModeSwitch(1);
          ow_kprintf("[SUCS] request: %s\r\n",
                     mode == 3 ? "staged, reboot required (or 'sucs commit')"
                               : mode == 2 ? "already active"
                                           : mode == 1 ? "invalid mode"
                                                       : "error");
        } else if (ow_strcmp(arg, "commit") == 0 ||
                   ow_strcmp(arg, "apply") == 0) {
          /* The mode-change library stages a switch and asks for a reboot,
           * because a deployed system applies it from persistent storage on
           * the next boot.  This live test volume is a RAM disk, so a reboot
           * would discard the request (and all other state) before it could be
           * committed.  Committing here applies the staged mode to the running
           * kernel, which is the only way to actually exercise EXTENDED. */
          if (OwSucsCommitNow()) {
            ow_kprintf("[SUCS] committed: active=%s pending=%s reboot=0 "
                       "changes=%u\r\n",
                       OwSucsActiveMode() == 1 ? "EXTENDED" : "BASE",
                       OwSucsPendingMode() == 1 ? "EXTENDED" : "BASE",
                       OwSucsModeChangeCount());
          } else {
            ow_kprintf("[SUCS] nothing to commit (active=%s pending=%s)\r\n",
                       OwSucsActiveMode() == 0 ? "BASE" : "EXTENDED",
                       OwSucsPendingMode() == 0 ? "BASE" : "EXTENDED");
          }
        } else {
          ow_kprintf("Usage: sucs [status|base|ext|commit]\r\n");
        }
      } else if (ow_strcmp(cmd, "oktp") == 0) {
        /* SUTR-014 OKTP: the machine-readable OpenWindows text integration
         * profile.  Reports the cumulative KT levels, the matrix/gap/gate
         * counts, and runs the citation/level verification gate. */
        const char *oktp_bad_doc = (const char *)0;
        size_t oktp_bad_index = 0u;
        oktp_status_t oktp_st = OwSuperUnicodeOkTpVerify(&oktp_bad_doc,
                                                         &oktp_bad_index);
        ow_kprintf("[OKTP] %s\r\n", OwSuperUnicodeOkTpVersion());
        ow_kprintf("[OKTP] KT-0(encoding)=%u KT-1(bounded)=%u "
                   "KT-2(console)=%u\r\n",
                   OwSuperUnicodeOkTpLevelMet(OKTP_LEVEL_KT0) ? 1u : 0u,
                   OwSuperUnicodeOkTpLevelMet(OKTP_LEVEL_KT1) ? 1u : 0u,
                   OwSuperUnicodeOkTpLevelMet(OKTP_LEVEL_KT2) ? 1u : 0u);
        ow_kprintf("[OKTP] matrix=%u gaps=%u gates=%u\r\n",
                   (unsigned)OwSuperUnicodeOkTpMatrixCount(),
                   (unsigned)OwSuperUnicodeOkTpGapCount(),
                   (unsigned)OwSuperUnicodeOkTpGateCount());
        ow_kprintf("[STRATA] ready=%u head=0x%llX scp=%llu bancode_dropped=%llu bold=%u SUSICL=%s\r\n",
                   OwSuperUnicodeStrataReady() ? 1u : 0u,
                   (unsigned long long)OwSuperUnicodeStrataHeadRev(),
                   (unsigned long long)OwSuperUnicodeScpDirectiveCount(),
                   (unsigned long long)OwSuperUnicodeScpBancodeDropped(),
                   OwSuperUnicodeScpBoldActive() ? 1u : 0u,
                   OwSuperUnicodeStdicVersion());
        if (oktp_st == OKTP_OK) {
          ow_kprintf("[OKTP] verify=OK (citation/level gate passed)\r\n");
        } else {
          ow_kprintf("[OKTP] verify=FAILED %s doc=%s index=%u\r\n",
                     OwSuperUnicodeOkTpStatusName(oktp_st),
                     oktp_bad_doc ? oktp_bad_doc : "(structural)",
                     (unsigned)oktp_bad_index);
        }
      } else if (ow_strcmp(cmd, "locale") == 0) {
        char *arg = ow_strtok((void *)0, " ");
        if (!arg) {
          ow_kprintf("[LOCALE] %s (SUSICl/SLDF)\r\n",
                     OwSuperUnicodeGetLocale());
        } else if (OwSuperUnicodeSetLocale(arg)) {
          ow_kprintf("[LOCALE] set %s\r\n", OwSuperUnicodeGetLocale());
        } else {
          ow_kprintf("[LOCALE] unavailable tag '%s'\r\n", arg);
        }
      } else if (ow_strcmp(cmd, "strata") == 0) {
        char *sub = ow_strtok((void *)0, " ");
        if (!sub || ow_strcmp(sub, "status") == 0) {
          uint64_t main_head = 0u;
          (void)OwSuperUnicodeStrataBranchHead("main", &main_head);
          ow_kprintf("[STRATA] ready=%u sucd=%u head=0x%llX revs=%u "
                     "main=0x%llX\r\n",
                     OwSuperUnicodeStrataReady() ? 1u : 0u,
                     OwSuperUnicodeSucdReady() ? 1u : 0u,
                     (unsigned long long)OwSuperUnicodeStrataHeadRev(),
                     (unsigned)OwSuperUnicodeStrataRevisionCount(),
                     (unsigned long long)main_head);
        } else if (ow_strcmp(sub, "branch") == 0) {
          char *name = ow_strtok((void *)0, " ");
          if (!name) {
            ow_kprintf("Usage: strata branch <name>\r\n");
          } else {
            ow_kprintf("[STRATA] branch '%s': %s\r\n", name,
                       OwSuperUnicodeStrataBranchCreate(name) ? "created"
                                                              : "FAILED");
          }
        } else if (ow_strcmp(sub, "checkout") == 0) {
          char *what = ow_strtok((void *)0, " ");
          if (!what) {
            ow_kprintf("Usage: strata checkout <branch|rev-hex>\r\n");
          } else if (OwSuperUnicodeStrataCheckoutBranch(what)) {
            ow_kprintf("[STRATA] checked out branch '%s'\r\n", what);
          } else if (OwSuperUnicodeStrataCheckoutRev(
                         (uint64_t)ow_strtoull(what, (void *)0, 16))) {
            ow_kprintf("[STRATA] checked out rev 0x%llX\r\n",
                       (unsigned long long)OwSuperUnicodeStrataHeadRev());
          } else {
            ow_kprintf("[STRATA] checkout FAILED for '%s'\r\n", what);
          }
        } else if (ow_strcmp(sub, "allocate") == 0) {
          char *cp_s = ow_strtok((void *)0, " ");
          char *name = ow_strtok((void *)0, " ");
          if (!cp_s) {
            ow_kprintf("Usage: strata allocate <cp-hex> <name>\r\n");
          } else {
            uint32_t cp = (uint32_t)ow_strtoull(cp_s, (void *)0, 16);
            ow_kprintf("[STRATA] allocate U+%X '%s': %s\r\n", cp,
                       name ? name : "",
                       OwSuperUnicodeStrataAllocate(cp, name) ? "committed"
                                                              : "FAILED");
          }
        } else if (ow_strcmp(sub, "relocate") == 0) {
          char *src_s = ow_strtok((void *)0, " ");
          char *dst_s = ow_strtok((void *)0, " ");
          if (!src_s || !dst_s) {
            ow_kprintf("Usage: strata relocate <src-hex> <dst-hex>\r\n");
          } else {
            ow_kprintf("[STRATA] relocate U+%llX -> U+%llX: %s\r\n",
                       (unsigned long long)ow_strtoull(src_s, (void *)0, 16),
                       (unsigned long long)ow_strtoull(dst_s, (void *)0, 16),
                       OwSuperUnicodeStrataRelocate(
                           (uint32_t)ow_strtoull(src_s, (void *)0, 16),
                           (uint32_t)ow_strtoull(dst_s, (void *)0, 16))
                           ? "committed"
                           : "FAILED");
          }
        } else if (ow_strcmp(sub, "merge") == 0) {
          char *name = ow_strtok((void *)0, " ");
          uint32_t conflicts = 0u;
          if (!name) {
            ow_kprintf("Usage: strata merge <branch>\r\n");
          } else if (OwSuperUnicodeStrataMerge(name, &conflicts)) {
            ow_kprintf("[STRATA] merged '%s' (head=0x%llX)\r\n", name,
                       (unsigned long long)OwSuperUnicodeStrataHeadRev());
          } else if (conflicts != 0u) {
            ow_kprintf("[STRATA] merge '%s' CONFLICT (%u conflict(s))\r\n",
                       name, conflicts);
          } else {
            ow_kprintf("[STRATA] merge FAILED for '%s'\r\n", name);
          }
        } else if (ow_strcmp(sub, "save") == 0) {
          ow_kprintf("[STRATA] persist: %s\r\n",
                     OwSuperUnicodeStrataPersist() ? "saved" : "FAILED");
        } else {
          ow_kprintf("Usage: strata "
                     "[status|branch <name>|checkout <branch|rev>|"
                     "allocate <cp> <name>|relocate <src> <dst>|"
                     "merge <branch>|save]\r\n");
        }
      } else if (ow_strcmp(cmd, "char") == 0) {
        char *name = ow_strtok((void *)0, " ");
        uint8_t bytes[64];
        size_t blen = 0u;
        if (!name) {
          ow_kprintf("Usage: char <NAMED-SEQUENCE>\r\n");
        } else if (OwSuperUnicodeResolveNamedSequence(name, bytes,
                                                      sizeof(bytes), &blen)) {
          uint32_t cp = 0u;
          size_t i;
          ow_kprintf("[CHAR] %s ->", name);
          OwSuperUnicodeDecodeReset();
          for (i = 0u; i < blen; i++) {
            if (OwSuperUnicodeDecodeByte(bytes[i], &cp)) {
              ow_kprintf(" U+%04X", cp);
            }
          }
          ow_kprintf("  echo: ");
          shell_echo_bytes(bytes, blen);
          ow_kprintf("\r\n");
          /* Per-codepoint property report (SSP/SIP/SUKEMET/SUEAS/SUEPS
           * through the façade): script, width, SUVMP state/name, and
           * whichever specialized property registers the codepoint. */
          OwSuperUnicodeDecodeReset();
          for (i = 0u; i < blen; i++) {
            if (OwSuperUnicodeDecodeByte(bytes[i], &cp)) {
              uint32_t eff = 0u;
              uint32_t width = 0u;
              uint32_t state = 0u;
              char cname[96];
              size_t nlen = 0u;
              uint16_t radical = 0u;
              uint8_t strokes = 0u;
              uint8_t gardiner = 0u;
              uint8_t core = 0u;
              uint32_t hflags = 0u;
              uint32_t pflags = 0u;
              ow_kprintf("[CHAR]   U+%04X script=%u", cp,
                         OwSuperUnicodeCpScript(cp));
              if (OwSuperUnicodeCpTextInfo(cp, &eff, &width, &state, cname,
                                           sizeof(cname), &nlen)) {
                ow_kprintf(" w=%u state=%u units=%u name=\"%s\"", width,
                           state, OwSuperUnicodeCpColumnUnits(cp),
                           nlen > 0u ? cname : "?");
              }
              if (OwSuperUnicodeCpIdeographicProps(cp, &radical, &strokes,
                                                   (uint32_t *)0)) {
                ow_kprintf(" ideo(rad=%u,str=%u)", radical, strokes);
              }
              if (OwSuperUnicodeCpHieroglyphInfo(cp, &gardiner, &core,
                                                 &hflags)) {
                ow_kprintf(" hiero(gard=%u,core=%u,kind=0x%X)", gardiner,
                           core, hflags);
              }
              if (OwSuperUnicodeCpPresentation(cp, &pflags) &&
                  (pflags & OW_SU_PRES_EMOJI) != 0u) {
                ow_kprintf(" pres=0x%X", pflags);
              }
              ow_kprintf("\r\n");
            }
          }
        } else {
          ow_kprintf("[CHAR] unknown named sequence '%s'\r\n", name);
        }
      } else if (ow_strcmp(cmd, "regex") == 0) {
        char *pattern = ow_strtok((void *)0, " ");
        char *text = pattern ? shell_tail_after(pattern) : (char *)0;
        bool matched = false;
        if (!pattern || !text) {
          ow_kprintf("Usage: regex <pattern> <text>\r\n");
        } else if (OwSuperUnicodeRegexTest((const uint8_t *)pattern,
                                           ow_strlen(pattern),
                                           (const uint8_t *)text,
                                           ow_strlen(text), &matched)) {
          ow_kprintf("[REGEX] %s\r\n", matched ? "MATCH" : "no match");
        } else {
          ow_kprintf("[REGEX] invalid pattern or text\r\n");
        }
      } else if (ow_strcmp(cmd, "find") == 0) {
        char *pattern = ow_strtok((void *)0, " ");
        uint32_t count = 0;
        OW_STATUS fst;
        if (!pattern) {
          ow_kprintf("Usage: find <regex-pattern>\r\n");
          continue;
        }
        fst = OwFsOwfsListFiltered(g_CwdInode, (const uint8_t *)pattern,
                                   (uint32_t)ow_strlen(pattern), &count);
        if (ow_status_success(fst)) {
          ow_kprintf("[FIND] %s: %u entr%s\r\n", g_CwdPath, count,
                     count == 1u ? "y" : "ies");
        } else {
          ow_kprintf("[FIND] FAILED (code 0x%X)\r\n", (unsigned int)fst);
        }
      } else if (ow_strcmp(cmd, "date") == 0) {
        /* SUSCIL/SLDF date formatting of the uptime clock (epoch
         * 2026-01-01 + uptime days; civil-from-days conversion). */
        uint64_t ms = OwHalUptimeMs();
        uint64_t days = ms / 86400000ull;
        uint64_t rem = ms % 86400000ull;
        ow_su_datetime_t dt;
        uint8_t bytes[160];
        size_t produced = 0u;
        /* Add the uptime days onto the 2026-01-01 epoch date. */
        {
          int64_t yy = 2026;
          uint32_t mm = 1u;
          uint32_t dd = 1u;
          uint64_t left = days;
          for (;;) {
            static const uint8_t mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
            uint32_t dim = mdays[mm - 1u];
            if (mm == 2u &&
                ((yy % 4 == 0 && yy % 100 != 0) || yy % 400 == 0)) {
              dim = 29u;
            }
            if (left < dim) {
              dd = 1u + (uint32_t)left;
              break;
            }
            left -= dim;
            mm++;
            if (mm > 12u) {
              mm = 1u;
              yy++;
            }
          }
          dt.year = (int32_t)yy;
          dt.month = (uint8_t)mm;
          dt.day = (uint8_t)dd;
        }
        dt.hour = (uint8_t)(rem / 3600000ull);
        dt.minute = (uint8_t)((rem % 3600000ull) / 60000ull);
        dt.second = (uint8_t)((rem % 60000ull) / 1000ull);
        dt.nanosecond = 0u;
        dt.tz_offset_minutes = 0;
        ow_kprintf("[DATE] uptime %llu ms\r\n", (unsigned long long)ms);
        if (OwSuperUnicodeFormatDateTime(&dt, OW_SU_DATETIME_BOTH,
                                         OW_SU_STYLE_MEDIUM, bytes,
                                         sizeof(bytes), &produced)) {
          ow_kprintf("[DATE] ");
          shell_echo_bytes(bytes, produced);
          ow_kprintf("\r\n");
        } else {
          ow_kprintf("[DATE] SUSCIL formatting unavailable\r\n");
        }
      } else if (ow_strcmp(cmd, "money") == 0) {
        char *amount = ow_strtok((void *)0, " ");
        char *code = ow_strtok((void *)0, " ");
        uint8_t bytes[160];
        size_t produced = 0u;
        if (!amount) {
          ow_kprintf("Usage: money <amount> [currency-code]\r\n");
        } else if (OwSuperUnicodeFormatCurrency(amount, code ? code : "USD",
                                                bytes, sizeof(bytes),
                                                &produced)) {
          ow_kprintf("[MONEY] ");
          shell_echo_bytes(bytes, produced);
          ow_kprintf("\r\n");
        } else {
          ow_kprintf("[MONEY] formatting FAILED for '%s'\r\n", amount);
        }
      } else if (ow_strcmp(cmd, "fold") == 0) {
        char *text = shell_tail_after(cmd);
        uint8_t bytes[640];
        size_t produced = 0u;
        if (!text || !text[0]) {
          ow_kprintf("Usage: fold <text>\r\n");
        } else if (OwSuperUnicodeTransliterateFold((const uint8_t *)text,
                                                   ow_strlen(text), false,
                                                   bytes, sizeof(bytes),
                                                   &produced)) {
          ow_kprintf("[FOLD] ");
          shell_echo_bytes(bytes, produced);
          ow_kprintf("\r\n");
        } else {
          ow_kprintf("[FOLD] FAILED (malformed SUTF or too long)\r\n");
        }
      } else if (ow_strcmp(cmd, "hostname") == 0) {
        char *name = ow_strtok((void *)0, " ");
        if (!name) {
          ow_kprintf("[HOST] %s\r\n", OwNetGetHostname());
        } else if (!OwSuperUnicodeValidDomainLabel((const uint8_t *)name,
                                                   ow_strlen(name))) {
          ow_kprintf("[HOST] '%s' is not a valid SIDN label\r\n", name);
        } else if (ow_status_success(OwNetSetHostname(name))) {
          ow_kprintf("[HOST] set %s\r\n", OwNetGetHostname());
        } else {
          ow_kprintf("[HOST] FAILED\r\n");
        }
      } else if (ow_strcmp(cmd, "link") == 0) {
        char *text = shell_tail_after(cmd);
        ow_su_link_span_t spans[16];
        size_t found = 0u;
        uint32_t cps[256];
        size_t cp_count = 0u;
        size_t blen = 0u;
        size_t i;
        if (!text || !text[0]) {
          ow_kprintf("Usage: link <text>\r\n");
          continue;
        }
        blen = ow_strlen(text);
        OwSuperUnicodeDecodeReset();
        for (i = 0u; i < blen && cp_count < 256u; i++) {
          uint32_t cp = 0u;
          if (OwSuperUnicodeDecodeByte((uint8_t)text[i], &cp)) {
            cps[cp_count++] = cp;
          }
        }
        found = OwSuperUnicodeScanLinks((const uint8_t *)text, blen, spans,
                                        16u);
        ow_kprintf("[LINK] %u link(s)\r\n", (unsigned)found);
        for (i = 0u; i < found; i++) {
          uint32_t j;
          ow_kprintf("[LINK] kind=%u [%u,%u): ", spans[i].kind,
                     spans[i].start_cp, spans[i].end_cp);
          for (j = spans[i].start_cp; j < spans[i].end_cp && j < 256u; j++) {
            uint8_t enc[6];
            size_t enc_len = 0u;
            if (OwSuperUnicodeEncodeCp(cps[j], enc, sizeof(enc), &enc_len)) {
              shell_echo_bytes(enc, enc_len);
            }
          }
          ow_kprintf("\r\n");
        }
      } else if (ow_strcmp(cmd, "vip") == 0) {
        char *sub = ow_strtok((void *)0, " ");
        uint32_t code;
        if (!sub) {
          ow_kprintf("Usage: vip <mount|resolve|index|lookup|verify>\r\n");
          continue;
        }
        if (ow_strcmp(sub, "mount") == 0) {
          char *v = ow_strtok((void *)0, " ");
          char *s = ow_strtok((void *)0, " ");
          char *l = ow_strtok((void *)0, " ");
          if (!v || !s || !l) {
            ow_kprintf("Usage: vip mount <vol> <sector> <label>\r\n");
            continue;
          }
          code = OwVipRegisterVolume((uint32_t)ow_strtoull(v, (void *)0, 10),
                                     ow_strtoull(s, (void *)0, 10), l);
          ow_kprintf("[VIP] mount code 0x%X\r\n", code);
        } else if (ow_strcmp(sub, "resolve") == 0) {
          char *v = ow_strtok((void *)0, " ");
          uint64_t base = 0;
          if (!v) {
            ow_kprintf("Usage: vip resolve <vol>\r\n");
            continue;
          }
          code = OwVipResolveVolume((uint32_t)ow_strtoull(v, (void *)0, 10),
                                    &base);
          if (OwVipIsSuccessCode(code)) {
            ow_kprintf("[VIP] volume %u base LBA %llu\r\n",
                       (unsigned int)ow_strtoull(v, (void *)0, 10),
                       (unsigned long long)base);
          } else {
            ow_kprintf("[VIP] resolve failed code 0x%X\r\n", code);
          }
        } else if (ow_strcmp(sub, "index") == 0) {
          char *p = ow_strtok((void *)0, " ");
          char *so = ow_strtok((void *)0, " ");
          char *fl = ow_strtok((void *)0, " ");
          if (!p || !so || !fl) {
            ow_kprintf("Usage: vip index <path> <sector> <flags>\r\n");
            continue;
          }
          code = OwVipIndexInsert(p, ow_strtoull(so, (void *)0, 10),
                                  (uint32_t)ow_strtoull(fl, (void *)0, 16));
          ow_kprintf("[VIP] index code 0x%X (entries=%d)\r\n", code,
                     OwVipIndexEntryCount());
        } else if (ow_strcmp(sub, "lookup") == 0) {
          char *p = ow_strtok((void *)0, " ");
          uint64_t so = 0;
          uint32_t fl = 0;
          if (!p) {
            ow_kprintf("Usage: vip lookup <path>\r\n");
            continue;
          }
          code = OwVipIndexLookup(p, &so, &fl);
          if (OwVipIsSuccessCode(code)) {
            ow_kprintf("[VIP] '%s' sector_offset=%llu flags=0x%X\r\n", p,
                       (unsigned long long)so, fl);
          } else {
            ow_kprintf("[VIP] lookup miss code 0x%X\r\n", code);
          }
        } else if (ow_strcmp(sub, "verify") == 0) {
          code = OwVipVerifyIndex();
          ow_kprintf("[VIP] integrity code 0x%X (entries=%d)\r\n", code,
                     OwVipIndexEntryCount());
        } else {
          ow_kprintf("Unknown vip subcommand.\r\n");
        }
      } else if (ow_strcmp(cmd, "fs") == 0) {
        char *sub = ow_strtok((void *)0, " ");
        OW_STATUS st;
        if (!sub) {
          ow_kprintf(
              "Usage: fs "
              "<format|mount|umount|mkdir|create|write|read|list|status>\r\n");
          continue;
        }
        if (ow_strcmp(sub, "format") == 0) {
          char *label = ow_strtok((void *)0, " ");
          if (!label)
            label = (char *)"OWINIT";
          st = OwFsOwfsFormat((const uint8_t *)label,
                              (uint32_t)ow_strlen(label));
          ow_kprintf("[FS] format: %s (code 0x%X)\r\n",
                     ow_status_success(st) ? "OK" : "FAILED", (unsigned int)st);
        } else if (ow_strcmp(sub, "mount") == 0) {
          st = OwFsOwfsMount();
          ow_kprintf("[FS] owfs mount: %s (code 0x%X)\r\n",
                     ow_status_success(st) ? "OK" : "FAILED", (unsigned int)st);
        } else if (ow_strcmp(sub, "umount") == 0) {
          st = OwFsOwfsUnmount();
          ow_kprintf("[FS] owfs umount: %s (code 0x%X)\r\n",
                     ow_status_success(st) ? "OK" : "FAILED", (unsigned int)st);
        } else if (ow_strcmp(sub, "mkdir") == 0) {
          char *n = ow_strtok((void *)0, " ");
          uint32_t ino = 0;
          if (!n) {
            ow_kprintf("Usage: fs mkdir <name>\r\n");
            continue;
          }
          st = OwFsOwfsMkdir(n, &ino);
          ow_kprintf("[FS] mkdir '%s': %s (ino %u, code 0x%X)\r\n", n,
                     ow_status_success(st) ? "OK" : "FAILED", ino,
                     (unsigned int)st);
        } else if (ow_strcmp(sub, "create") == 0) {
          char *n = ow_strtok((void *)0, " ");
          uint32_t ino = 0;
          if (!n) {
            ow_kprintf("Usage: fs create <name>\r\n");
            continue;
          }
          st = OwFsOwfsCreate(n, &ino);
          ow_kprintf("[FS] create '%s': %s (ino %u, code 0x%X)\r\n", n,
                     ow_status_success(st) ? "OK" : "FAILED", ino,
                     (unsigned int)st);
        } else if (ow_strcmp(sub, "write") == 0) {
          char *n = ow_strtok((void *)0, " ");
          char *t = shell_tail_after(n);
          if (!n || !t) {
            ow_kprintf("Usage: fs write <name> <text>\r\n");
            continue;
          }
          st = OwFsOwfsWrite(n, (const uint8_t *)t, (uint32_t)ow_strlen(t));
          ow_kprintf("[FS] write '%s': %s (code 0x%X)\r\n", n,
                     ow_status_success(st) ? "OK" : "FAILED", (unsigned int)st);
        } else if (ow_strcmp(sub, "read") == 0) {
          char *n = ow_strtok((void *)0, " ");
          uint8_t buf[512];
          uint32_t got = 0;
          if (!n) {
            ow_kprintf("Usage: fs read <name>\r\n");
            continue;
          }
          ow_memset(buf, 0, sizeof(buf));
          st = OwFsOwfsRead(n, buf, sizeof(buf) - 1, &got);
          if (ow_status_success(st)) {
            ow_kprintf("[FS] read '%s' (%u bytes):\r\n---\r\n%s\r\n---\r\n", n,
                       got, (char *)buf);
          } else {
            ow_kprintf("[FS] read '%s': FAILED (code 0x%X)\r\n", n,
                       (unsigned int)st);
          }
        } else if (ow_strcmp(sub, "list") == 0) {
          uint32_t count = 0;
          st = OwFsOwfsList(&count);
          ow_kprintf("[FS] list root: %s (%u entries)\r\n",
                     ow_status_success(st) ? "OK" : "FAILED", count);
        } else if (ow_strcmp(sub, "status") == 0) {
          ow_kprintf("[FS] OWFS: %s  free blocks: %u\r\n",
                     OwDiskOwfsMounted() ? "MOUNTED" : "DETACHED",
                     (unsigned int)OwFsOwfsFreeBlocks());
          ow_kprintf("[FS] USFS: %s  free blocks: %u\r\n",
                     OwDiskUsfsMounted() ? "MOUNTED" : "DETACHED",
                     (unsigned int)OwFsUsfsFreeBlocks());
        } else {
          ow_kprintf("Unknown fs subcommand.\r\n");
        }
      } else if (ow_strcmp(cmd, "trap") == 0) {
        char *type = ow_strtok((void *)0, " ");
        if (!type) {
          ow_kprintf("Usage: trap <div0|gp|pf|ud|ss|df|bp>\r\n");
          ow_kprintf("  div0 - #DE (Vector 0: Divide Error)\r\n");
          ow_kprintf("  bp   - #BP (Vector 3: Breakpoint)\r\n");
          ow_kprintf("  ud   - #UD (Vector 6: Invalid Opcode)\r\n");
          ow_kprintf("  df   - #DF (Vector 8: Double Fault)\r\n");
          ow_kprintf("  ss   - #SS (Vector 12: Stack-Segment Fault)\r\n");
          ow_kprintf("  gp   - #GP (Vector 13: General Protection Fault)\r\n");
          ow_kprintf("  pf   - #PF (Vector 14: Page Fault)\r\n");
          continue;
        }
        if (ow_strcmp(type, "div0") == 0 || ow_strcmp(type, "de") == 0) {
          execute_trap("Divide Error", 0x00000000U,
                       "Divide by zero fault (#DE)");
        } else if (ow_strcmp(type, "gp") == 0 || ow_strcmp(type, "gpf") == 0) {
          execute_trap("General Protection", 0x0000000DU,
                       "General protection fault (#GP)");
        } else if (ow_strcmp(type, "pf") == 0 ||
                   ow_strcmp(type, "pagefault") == 0) {
          execute_trap("Page Fault", 0x0000000EU,
                       "Unmapped page translation fault (#PF)");
        } else if (ow_strcmp(type, "ud") == 0 || ow_strcmp(type, "ud2") == 0 ||
                   ow_strcmp(type, "invalid") == 0) {
          execute_trap("Invalid Opcode", 0x00000006U,
                       "Undefined instruction (#UD / ud2)");
        } else if (ow_strcmp(type, "ss") == 0 ||
                   ow_strcmp(type, "stack") == 0) {
          execute_trap("Stack-Segment Fault", 0x0000000CU,
                       "Stack-segment or alignment violation (#SS)");
        } else if (ow_strcmp(type, "df") == 0 ||
                   ow_strcmp(type, "doublefault") == 0) {
          execute_trap("Double Fault", 0x00000008U,
                       "Double fault exception (#DF)");
        } else if (ow_strcmp(type, "bp") == 0 || ow_strcmp(type, "int3") == 0) {
          execute_trap("Breakpoint", 0x00000003U,
                       "Breakpoint trap (#BP / int3)");
        } else if (ow_strcmp(type, "of") == 0 || ow_strcmp(type, "into") == 0) {
          execute_trap("Overflow", 0x00000004U, "Overflow trap (#OF / into)");
        } else {
          ow_kprintf(
              "Unknown trap type '%s'. Type 'trap' for available vectors.\r\n",
              type);
        }
      } else if (ow_strcmp(cmd, "nuke") == 0) {
        char *code_str = ow_strtok((void *)0, " ");
        uint32_t code;
        if (!code_str) {
          ow_kprintf("Usage: nuke <bancode_hex>\r\n");
          continue;
        }
        code = (uint32_t)ow_strtoull(code_str, (void *)0, 16);
        OwDiagBanHammer(code, "shell", "Manual nuke");
      } else if (ow_strcmp(cmd, "shutdown") == 0 ||
                 ow_strcmp(cmd, "poweroff") == 0 ||
                 ow_strcmp(cmd, "power") == 0) {
        ow_kprintf("[SHUTDOWN] poweroff requested\r\n");
        OwRcShutdown();
        OwAcpiPowerOff();
      } else if (ow_strcmp(cmd, "reboot") == 0 ||
                 ow_strcmp(cmd, "reset") == 0) {
        ow_kprintf("[SHUTDOWN] restart requested\r\n");
        OwRcRestart();
        OwAcpiReset();
      } else if (ow_strcmp(cmd, "acpi") == 0) {
        OwAcpiStatus();
      } else if (ow_strcmp(cmd, "safeoff") == 0) {
        /* Secret command: not listed in help. The switch is only
         * usable through the Ring 3 system-call gateway; the kernel
         * never arms the soft power-off screen on its own. */
        char *state = ow_strtok((void *)0, " ");
        bool enable;
        if (!state) {
          ow_kprintf("Usage: safeoff <on|off>\r\n");
          continue;
        }
        enable = (ow_strcmp(state, "on") == 0);
        if (ow_status_success(OwApiSetSafePowerOffScreen(enable))) {
          ow_kprintf("[ACPI] safe power-off screen: %s\r\n",
                     enable ? "armed" : "disarmed");
        } else {
          ow_kprintf(
              "[ACPI] gateway rejected safe power-off screen request\r\n");
        }
      } else if (ow_strcmp(cmd, "autoreboot") == 0) {
        /* Usermode-only crash screen autoreboot control. */
        char *state = ow_strtok((void *)0, " ");
        bool enable;
        if (!state) {
          ow_kprintf("Usage: autoreboot <on|off>\r\n");
          continue;
        }
        enable = (ow_strcmp(state, "on") == 0 || ow_strcmp(state, "1") == 0 ||
                  ow_strcmp(state, "enable") == 0 || ow_strcmp(state, "true") == 0);
        if (ow_status_success(OwApiSetAutoReboot(enable))) {
          ow_kprintf("[CRASH] autoreboot: %s\r\n", enable ? "enabled" : "disabled");
        } else {
          ow_kprintf("[CRASH] gateway rejected autoreboot request\r\n");
        }
      } else if (ow_strcmp(cmd, "kdump") == 0) {
        /* Usermode-only crash screen kdump control. */
        char *state = ow_strtok((void *)0, " ");
        bool enable;
        if (!state) {
          ow_kprintf("Usage: kdump <on|off>\r\n");
          continue;
        }
        enable = (ow_strcmp(state, "on") == 0 || ow_strcmp(state, "1") == 0 ||
                  ow_strcmp(state, "enable") == 0 || ow_strcmp(state, "true") == 0);
        if (ow_status_success(OwApiSetKdump(enable))) {
          ow_kprintf("[CRASH] kdump: %s\r\n", enable ? "enabled" : "disabled");
        } else {
          ow_kprintf("[CRASH] gateway rejected kdump request\r\n");
        }
      } else {
        ow_kprintf("Unknown command. Type 'help'.\r\n");
      }
    }
  }
  return OW_SUCCESS;
}
