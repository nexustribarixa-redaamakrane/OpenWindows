/* owsh_core.h - shared native PowerShell-styled shell core for OWSH/OWRS.
 * Freestanding C99, no libc, no .NET/PowerShell runtime.
 * Uses the Ring-3 OW gate ABI (emergency/ow_gate.h). */
#ifndef OWSH_CORE_H
#define OWSH_CORE_H

#include "ow_gate.h"

typedef unsigned char      owsh_u8;
typedef unsigned int       owsh_u32;
typedef unsigned long long owsh_u64;
typedef long long          owsh_i64;

#define OWSH_MAX_LINE 256
#define OWSH_MAX_ARGS 16
#define OWSH_MAX_NAME 64

static inline owsh_u32 owsh_strlen(const char* s){ owsh_u32 n=0; while(s && s[n]) n++; return n; }
static inline int owsh_streq(const char* a, const char* b){ owsh_u32 i=0; if(!a||!b) return 0; while(a[i] && b[i]){ if(a[i]!=b[i]) return 0; i++; } return a[i]==b[i]; }
static inline int owsh_starts(const char* s, const char* p){ owsh_u32 i=0; if(!s||!p) return 0; while(p[i]){ if(s[i]!=p[i]) return 0; i++; } return 1; }
static inline char owsh_lower(char c){ if(c>='A'&&c<='Z') return (char)(c+('a'-'A')); return c; }
static inline int owsh_ieq(const char* a, const char* b){ owsh_u32 i=0; if(!a||!b) return 0; while(a[i]&&b[i]){ if(owsh_lower(a[i])!=owsh_lower(b[i])) return 0; i++; } return a[i]==b[i]; }
static inline int owsh_ieq_n(const char* a, const char* b, owsh_u32 n){ owsh_u32 i=0; for(i=0;i<n;i++){ char ca=a?a[i]:0; char cb=b?b[i]:0; if(owsh_lower(ca)!=owsh_lower(cb)) return 0; if(!ca) return 1; } return 1; }
static inline void owsh_copy(char* dst, owsh_u32 cap, const char* src){ owsh_u32 i=0; if(!dst||cap==0) return; if(!src){ dst[0]=0; return; } while(src[i] && i+1<cap){ dst[i]=src[i]; i++; } dst[i]=0; }

static inline void owsh_puts(const char* s){ (void)ow_gate_puts(s); }
static inline void owsh_putc(char c){ ow_gate_putc(c); }
static inline void owsh_put_u32(owsh_u32 v){ char b[16]; int i=0; if(v==0){ owsh_putc('0'); return; } while(v && i<15){ b[i++]=(char)('0'+(v%10)); v/=10; } while(i--) owsh_putc(b[i]); }
static inline void owsh_put_i64(owsh_i64 v){ if(v<0){ owsh_putc('-'); owsh_put_u32((owsh_u32)(0-v)); } else owsh_put_u32((owsh_u32)v); }

static inline int owsh_readline(char* out, owsh_u32 cap){
    owsh_u32 n=0; if(!out||cap==0) return 0; out[0]=0;
    for(;;){
        int c = ow_gate_getc_wait();
        if(c=='\r' || c=='\n'){ owsh_puts("\n"); out[n]=0; return (int)n; }
        if((c==8 || c==127) && n>0){ n--; out[n]=0; owsh_puts("\b \b"); continue; }
        if(c>=32 && c<127 && n+1<cap){ out[n++]=(char)c; out[n]=0; owsh_putc((char)c); }
    }
}

static inline owsh_u32 owsh_split(char* line, char** argv, owsh_u32 maxv){
    owsh_u32 argc=0; char* p=line; int inq=0;
    if(!line||!argv||maxv==0) return 0;
    while(*p){
        while(*p==' '||*p=='\t'||*p=='\r'||*p=='\n') p++;
        if(!*p) break;
        if(argc+1>=maxv) break;
        argv[argc++]=p;
        while(*p){
            if(*p=='"'){ inq=!inq; /* remove quote by shifting left */ {
                char* q=p; while(*q){ *q=*(q+1); q++; } continue; }
            }
            if(!inq && (*p==' '||*p=='\t'||*p=='\r'||*p=='\n')) break;
            p++;
        }
        if(*p){ *p++=0; }
    }
    argv[argc]=0;
    return argc;
}

/* Canonical command names are PowerShell-styled Verb-Noun. */
static inline const char* owsh_canonical(const char* cmd){
    if(!cmd||!cmd[0]) return "";
    if(owsh_ieq(cmd,"help")||owsh_ieq(cmd,"Get-Help")||owsh_ieq(cmd,"man")||owsh_ieq(cmd,"?")) return "Get-Help";
    if(owsh_ieq(cmd,"clear")||owsh_ieq(cmd,"cls")||owsh_ieq(cmd,"Clear-Host")) return "Clear-Host";
    if(owsh_ieq(cmd,"exit")||owsh_ieq(cmd,"quit")||owsh_ieq(cmd,"Exit-Shell")) return "Exit-Shell";
    if(owsh_ieq(cmd,"echo")||owsh_ieq(cmd,"Write-Output")) return "Write-Output";
    if(owsh_ieq(cmd,"pwd")||owsh_ieq(cmd,"gl")||owsh_ieq(cmd,"Get-Location")) return "Get-Location";
    if(owsh_ieq(cmd,"ls")||owsh_ieq(cmd,"dir")||owsh_ieq(cmd,"gci")||owsh_ieq(cmd,"Get-ChildItem")) return "Get-ChildItem";
    if(owsh_ieq(cmd,"cat")||owsh_ieq(cmd,"type")||owsh_ieq(cmd,"gc")||owsh_ieq(cmd,"Get-Content")) return "Get-Content";
    if(owsh_ieq(cmd,"ps")||owsh_ieq(cmd,"gps")||owsh_ieq(cmd,"Get-Process")) return "Get-Process";
    if(owsh_ieq(cmd,"ver")||owsh_ieq(cmd,"version")||owsh_ieq(cmd,"Get-Version")) return "Get-Version";
    if(owsh_ieq(cmd,"mem")||owsh_ieq(cmd,"Get-Memory")) return "Get-Memory";
    if(owsh_ieq(cmd,"sysinfo")||owsh_ieq(cmd,"Get-SystemInfo")) return "Get-SystemInfo";
    if(owsh_ieq(cmd,"run")||owsh_ieq(cmd,"start")||owsh_ieq(cmd,"Start-Process")) return "Start-Process";
    if(owsh_ieq(cmd,"fs")||owsh_ieq(cmd,"Get-Storage")) return "Get-Storage";
    if(owsh_ieq(cmd,"reboot")||owsh_ieq(cmd,"Restart-Computer")) return "Restart-Computer";
    if(owsh_ieq(cmd,"alias")||owsh_ieq(cmd,"gal")||owsh_ieq(cmd,"Get-Alias")) return "Get-Alias";
    if(owsh_ieq(cmd,"gcm")||owsh_ieq(cmd,"Get-Command")) return "Get-Command";
    if(owsh_ieq(cmd,"history")||owsh_ieq(cmd,"h")||owsh_ieq(cmd,"Get-History")) return "Get-History";
    return cmd;
}

/* Find named argument value: -Name value. Returns 1 if found. */
static inline int owsh_arg_named(int argc, char** argv, const char* name, const char** out){
    int i; if(out) *out=0;
    for(i=1;i<argc;i++){
        if(argv[i][0]=='-' && owsh_ieq(argv[i]+1,name)){
            if(i+1<argc){ if(out) *out=argv[i+1]; return 1; }
            if(out) *out="";
            return 1;
        }
    }
    return 0;
}
static inline const char* owsh_arg_pos(int argc, char** argv, int pos){
    int i, n=0;
    for(i=1;i<argc;i++){
        if(argv[i][0]=='-'){ /* skip option; skip value if next is non-option and not known bool */ i++; continue; }
        n++; if(n==pos) return argv[i];
    }
    /* fallback: first non-dash arg after command */
    for(i=1;i<argc;i++){ if(argv[i][0]!='-') { if(pos==1) return argv[i]; pos--; } }
    return 0;
}

static inline void owsh_print_obj_kv(const char* k, const char* v){ owsh_puts(k); owsh_puts(": "); owsh_puts(v?v:""); owsh_puts("\n"); }

/* Minimal object model for PowerShell-styled output.
 * Objects are property rows (Name/Value). Pipelines pass rows by calling the
 * next stage for each row; no .NET/runtime required. */
typedef struct {
    const char* name;
    const char* value;
} OWSH_PROP;

typedef struct {
    const OWSH_PROP* props;
    owsh_u32 count;
} OWSH_OBJECT;

typedef void (*owsh_obj_sink)(void* ctx, const OWSH_OBJECT* obj);

static inline void owsh_obj_emit(owsh_obj_sink sink, void* ctx, const OWSH_OBJECT* obj){
    if (sink && obj) sink(ctx, obj);
}

static inline void owsh_fmt_table_sink(void* ctx, const OWSH_OBJECT* obj){
    owsh_u32 i;
    (void)ctx;
    if(!obj) return;
    for(i=0;i<obj->count;i++){
        owsh_puts(obj->props[i].name ? obj->props[i].name : "");
        owsh_puts(": ");
        owsh_puts(obj->props[i].value ? obj->props[i].value : "");
        owsh_puts("\n");
    }
    owsh_puts("\n");
}

/* Simple pipeline: Where-Object Property Equals Value */
static inline int owsh_obj_match_eq(const OWSH_OBJECT* obj, const char* prop, const char* value){
    owsh_u32 i;
    if(!obj||!prop||!value) return 0;
    for(i=0;i<obj->count;i++){
        if(owsh_ieq(obj->props[i].name, prop) && owsh_streq(obj->props[i].value, value)) return 1;
    }
    return 0;
}

#endif
