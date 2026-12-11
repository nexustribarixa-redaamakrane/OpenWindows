/* owrs.c - OpenWindows Restricted Shell (OWRS)
 * Restricted PowerShell-styled rescue shell. Native/freestanding.
 * No .NET, no external PowerShell runtime.
 */
#include "owsh_core.h"

#define OWSH_VERSION "0.1"

static void prompt(void) { owsh_puts("OWRS> "); }

static void cmd_help(void){
    owsh_puts("OWRS - restricted PowerShell-styled recovery shell\n");
    owsh_puts("Commands (Verb-Noun + aliases):\n");
    owsh_puts("  Get-Help (help,?)            Show this help\n");
    owsh_puts("  Get-Command (gcm)            List available commands\n");
    owsh_puts("  Get-Alias (gal,alias)        List aliases\n");
    owsh_puts("  Get-Location (pwd,gl)        Show current location (stub)\n");
    owsh_puts("  Get-ChildItem (ls,dir,gci)   List root entries (OWFS) - limited\n");
    owsh_puts("  Get-Content (cat,type,gc)    Show file content - limited\n");
    owsh_puts("  Get-SystemInfo (sysinfo)     Show basic system info\n");
    owsh_puts("  Get-Version (ver)            Show shell version\n");
    owsh_puts("  Start-Process (run,start)    Start an OWX image (restricted)\n");
    owsh_puts("  Clear-Host (cls,clear)       Clear screen\n");
    owsh_puts("  Exit-Shell (exit,quit)       Exit shell\n");
}

static void cmd_get_command(void){
    const char* cmds[] = {"Get-Help","Get-Command","Get-Alias","Get-Location","Get-ChildItem","Get-Content","Get-SystemInfo","Get-Version","Start-Process","Clear-Host","Exit-Shell",0};
    int i; for(i=0; cmds[i]; i++){ owsh_puts(cmds[i]); owsh_puts("\n"); }
}
static void cmd_alias(void){
    owsh_puts("Alias      Name\n-----      ----\n");
    owsh_puts("help,?     Get-Help\ncls,clear  Clear-Host\ngci,ls,dir Get-ChildItem\ngc,cat,type Get-Content\ngl,pwd     Get-Location\nrun,start  Start-Process\nver        Get-Version\nsysinfo    Get-SystemInfo\ngal,alias  Get-Alias\n");
}

static void cmd_sysinfo(void){
    owsh_print_obj_kv("Shell", "OWRS");
    owsh_print_obj_kv("Profile", "Restricted");
    owsh_print_obj_kv("Version", OWSH_VERSION);
    owsh_print_obj_kv("Runtime", "native/freestanding");
    owsh_puts("Pid: "); owsh_put_i64(ow_gate_getpid()); owsh_puts("\n");
}

static void cmd_ls(void){
    /* Restricted: we don't expose full FS API here; show known recovery targets. */
    owsh_puts("Name\n----\n");
    owsh_puts("owinit.owx\nowinitv.owx\nowrs.owx\nowsh.owx\n");
}

static void cmd_cat(int argc, char** argv){
    const char* name = owsh_arg_pos(argc, argv, 1);
    if(!name){ owsh_puts("Get-Content: missing -Path/name\n"); return; }
    owsh_puts("Get-Content: unavailable in restricted OWRS context for '");
    owsh_puts(name); owsh_puts("'\n");
}

static void cmd_run(int argc, char** argv){
    const char* name = owsh_arg_pos(argc, argv, 1);
    int64_t r;
    if(!name){ owsh_puts("Start-Process: missing image name\n"); return; }
    /* restricted allowlist */
    if(!owsh_ieq(name,"owinit.owx") && !owsh_ieq(name,"owinitv.owx") && !owsh_ieq(name,"owrs.owx") && !owsh_ieq(name,"owsh.owx")){
        owsh_puts("Start-Process: blocked by OWRS restricted profile: "); owsh_puts(name); owsh_puts("\n");
        return;
    }
    r = ow_gate_call(OW_GATE_PS_SPAWN_OWX, (int64_t)(uintptr_t)name, 0, 0);
    owsh_puts("Start-Process: pid="); owsh_put_i64(r); owsh_puts("\n");
}

static void dispatch(int argc, char** argv){
    const char* cmd;
    if(argc<=0) return;
    cmd = owsh_canonical(argv[0]);
    if(owsh_ieq(cmd,"Get-Help")) { cmd_help(); return; }
    if(owsh_ieq(cmd,"Get-Command")) { cmd_get_command(); return; }
    if(owsh_ieq(cmd,"Get-Alias")) { cmd_alias(); return; }
    if(owsh_ieq(cmd,"Clear-Host")) { owsh_puts("\x1b[2J\x1b[H"); return; }
    if(owsh_ieq(cmd,"Get-Version")) { owsh_puts("OWRS "); owsh_puts(OWSH_VERSION); owsh_puts(" (PowerShell-styled, restricted)\n"); return; }
    if(owsh_ieq(cmd,"Get-Location")) { owsh_puts("Path\n----\n/\n"); return; }
    if(owsh_ieq(cmd,"Get-ChildItem")) { cmd_ls(); return; }
    if(owsh_ieq(cmd,"Get-Content")) { cmd_cat(argc,argv); return; }
    if(owsh_ieq(cmd,"Get-SystemInfo")) { cmd_sysinfo(); return; }
    if(owsh_ieq(cmd,"Start-Process")) { cmd_run(argc,argv); return; }
    if(owsh_ieq(cmd,"Exit-Shell")) { owsh_puts("OWRS: exit requested (PID 1 should not exit).\n"); return; }
    owsh_puts("Unknown command: "); owsh_puts(argv[0]); owsh_puts("\n");
    owsh_puts("Try Get-Help.\n");
}

void owrs_main(void){
    char line[OWSH_MAX_LINE];
    char* argv[OWSH_MAX_ARGS];
    owsh_puts("\nOpenWindows Rescue Shell (OWRS) " OWSH_VERSION "\n");
    owsh_puts("Restricted PowerShell-styled recovery shell. Get-Help for commands.\n\n");
    for(;;){
        int argc;
        prompt();
        owsh_readline(line, sizeof(line));
        argc = (int)owsh_split(line, argv, OWSH_MAX_ARGS);
        if(argc <= 0) continue;
        dispatch(argc, argv);
    }
}
