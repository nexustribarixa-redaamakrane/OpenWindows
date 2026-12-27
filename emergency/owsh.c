/* owsh.c - OpenWindows Shell (OWSH)
 * Full PowerShell-styled shell (native/freestanding). Shares core with OWRS.
 * No .NET, no external PowerShell runtime.
 */
#include "owsh_core.h"

#define OWSH_VERSION "0.1"

static void prompt(void){ owsh_puts("OWSH> "); }

static void cmd_help(int argc, char** argv){
    const char* name = (argc > 1) ? argv[1] : (const char*)0;
    if(name && owsh_ieq(name,"-Name") && argc > 2) name = argv[2];
    if(name){
        const char* c = owsh_canonical(name);
        owsh_puts("Name: "); owsh_puts(c); owsh_puts("\n");
        if(owsh_ieq(c,"Start-Process")) owsh_puts("Syntax: Start-Process -FilePath <owx>\n");
        else if(owsh_ieq(c,"Write-Output")) owsh_puts("Syntax: Write-Output <text>\n");
        else if(owsh_ieq(c,"Get-Content")) owsh_puts("Syntax: Get-Content -Path <name>\n");
        else { owsh_puts("Syntax: "); owsh_puts(c); owsh_puts("\n"); }
        return;
    }
    owsh_puts("OWSH - PowerShell-styled OpenWindows shell\n");
    owsh_puts("Commands (Verb-Noun + aliases):\n");
    owsh_puts("  Get-Help (help,?)            Show help / Get-Help -Name <cmd>\n");
    owsh_puts("  Get-Command (gcm)            List commands\n");
    owsh_puts("  Get-Alias (gal,alias)        List aliases\n");
    owsh_puts("  Get-Location (pwd,gl)        Show location\n");
    owsh_puts("  Get-ChildItem (ls,dir,gci)   List entries (limited)\n");
    owsh_puts("  Get-Content (cat,type,gc)    Show file content (limited)\n");
    owsh_puts("  Get-Process (ps,gps)         Process info (limited)\n");
    owsh_puts("  Get-SystemInfo (sysinfo)     System info\n");
    owsh_puts("  Get-Version (ver)            Version\n");
    owsh_puts("  Write-Output (echo)          Echo text\n");
    owsh_puts("  Start-Process (run,start)    Start OWX image\n");
    owsh_puts("  Clear-Host (cls,clear)       Clear screen\n");
    owsh_puts("  Exit-Shell (exit,quit)       Exit shell\n");
}

static void cmd_get_command(void){
    static const char* cmds[] = {"Get-Help","Get-Command","Get-Alias","Get-Location","Get-ChildItem","Get-Content","Get-Process","Get-SystemInfo","Get-Version","Write-Output","Start-Process","Clear-Host","Exit-Shell",0};
    int i;
    owsh_puts("Name\n----\n");
    for(i=0;cmds[i];i++){
        owsh_puts(cmds[i]);
        owsh_puts("\n");
    }
}
static void cmd_alias(void){
    owsh_puts("Alias      Name\n-----      ----\n");
    owsh_puts("help,?     Get-Help\necho       Write-Output\ncls,clear  Clear-Host\ngci,ls,dir Get-ChildItem\ngc,cat,type Get-Content\ngl,pwd     Get-Location\ngps,ps     Get-Process\nrun,start  Start-Process\nver        Get-Version\nsysinfo    Get-SystemInfo\ngal,alias  Get-Alias\n");
}

static void cmd_sysinfo(void){
    owsh_print_obj_kv("Shell","OWSH");
    owsh_print_obj_kv("Profile","Full");
    owsh_print_obj_kv("Version",OWSH_VERSION);
    owsh_print_obj_kv("Runtime","native/freestanding");
    owsh_puts("Pid: "); owsh_put_i64(ow_gate_getpid()); owsh_puts("\n");
}

static void cmd_ls(void){
    owsh_puts("Name\n----\n");
    owsh_puts("owinit.owx\nowinitv.owx\nowrs.owx\nowsh.owx\n");
}

static void cmd_cat(int argc, char** argv){
    const char* name = owsh_arg_pos(argc,argv,1);
    if(!name){ owsh_puts("Get-Content: missing -Path/name\n"); return; }
    owsh_puts("Get-Content: not implemented in this minimal native build for '"); owsh_puts(name); owsh_puts("'\n");
}

static void cmd_run(int argc, char** argv){
    const char* name = owsh_arg_pos(argc,argv,1);
    int64_t r;
    if(!name){ owsh_puts("Start-Process: missing image name\n"); return; }
    r = ow_gate_call(OW_GATE_PS_SPAWN_OWX, (int64_t)(uintptr_t)name, 0, 0);
    owsh_puts("Start-Process: pid="); owsh_put_i64(r); owsh_puts("\n");
}

static void cmd_echo(int argc, char** argv){
    int i; for(i=1;i<argc;i++){ if(i>1) owsh_putc(' '); owsh_puts(argv[i]); } owsh_puts("\n");
}

static void dispatch(int argc,char** argv){
    const char* cmd = owsh_canonical(argv[0]);
    if(owsh_ieq(cmd,"Get-Help")) { cmd_help(argc,argv); return; }
    if(owsh_ieq(cmd,"Get-Command")) { cmd_get_command(); return; }
    if(owsh_ieq(cmd,"Get-Alias")) { cmd_alias(); return; }
    if(owsh_ieq(cmd,"Clear-Host")) { owsh_puts("\x1b[2J\x1b[H"); return; }
    if(owsh_ieq(cmd,"Get-Version")) { owsh_puts("OWSH "); owsh_puts(OWSH_VERSION); owsh_puts(" (PowerShell-styled)\n"); return; }
    if(owsh_ieq(cmd,"Get-Location")) { owsh_puts("Path\n----\n/\n"); return; }
    if(owsh_ieq(cmd,"Get-ChildItem")) { cmd_ls(); return; }
    if(owsh_ieq(cmd,"Get-Content")) { cmd_cat(argc,argv); return; }
    if(owsh_ieq(cmd,"Get-Process")) {
        owsh_puts("Id ProcessName\n-- -----------\n");
        owsh_puts("0  owsh (current) pid="); owsh_put_i64(ow_gate_getpid()); owsh_puts("\n");
        owsh_puts("(full process enumeration not wired yet)\n");
        return;
    }
    if(owsh_ieq(cmd,"Get-SystemInfo")) { cmd_sysinfo(); return; }
    if(owsh_ieq(cmd,"Write-Output")) { cmd_echo(argc,argv); return; }
    if(owsh_ieq(cmd,"Start-Process")) { cmd_run(argc,argv); return; }
    if(owsh_ieq(cmd,"Exit-Shell")) { owsh_puts("OWSH exiting.\n"); ow_gate_call(OW_GATE_PS_EXIT,0,0,0); return; }
    owsh_puts("Unknown command: "); owsh_puts(argv[0]); owsh_puts(". Try Get-Help.\n");
}

void owsh_main(void){
    char line[OWSH_MAX_LINE];
    char* argv[OWSH_MAX_ARGS];
    owsh_puts("\nOpenWindows Shell (OWSH) " OWSH_VERSION "\n");
    owsh_puts("PowerShell-styled native shell. Get-Help for commands.\n\n");
    for(;;){
        int argc;
        prompt();
        owsh_readline(line,sizeof(line));
        argc=(int)owsh_split(line,argv,OWSH_MAX_ARGS);
        if(argc<=0) continue;
        dispatch(argc,argv);
    }
}
