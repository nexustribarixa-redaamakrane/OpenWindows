/* owrs.c - OpenWindows rescue shell (OWRS), PowerShell-styled restricted shell. */
#include "owsh_core.h"

void* memcpy(void* dst, const void* src, unsigned long n);
void* memset(void* s, int c, unsigned long n);
void* memcpy(void* dst, const void* src, unsigned long n) {
    unsigned char* d=(unsigned char*)dst; const unsigned char* s=(const unsigned char*)src; unsigned long i;
    for(i=0;i<n;i++) d[i]=s[i]; return dst;
}
void* memset(void* s, int c, unsigned long n) {
    unsigned char* p=(unsigned char*)s; unsigned long i; for(i=0;i<n;i++) p[i]=(unsigned char)c; return s;
}

static uint64_t g_ticks;
static char g_line[OWSH_LINE_MAX];
static int g_len;

static const OWSH_CMD g_cmds[] = {
    {"Get-Help",      "Get",   "Help",      "Show help. Alias: help, ?", 1},
    {"Get-Command",   "Get",   "Command",   "List available commands.", 1},
    {"Get-Process",   "Get",   "Process",   "Show current process context. Alias: ps, who", 1},
    {"Get-Uptime",    "Get",   "Uptime",    "Show rescue shell uptime. Alias: uptime", 1},
    {"Start-Process", "Start", "Process",   "Start OWX image. Alias: spawn/start -Name <image>", 1},
    {"Get-Location",  "Get",   "Location",  "Show current location. Alias: pwd", 1},
    {"Exit-Shell",    "Exit",  "Shell",     "Exit rescue shell. Alias: exit, quit", 1}
};

static int cmd_is(const char *in, const OWSH_CMD *c) {
    char vn[64]; int i=0;
    if (owsh_streq(in, c->Name)) return 1;
    while (c->Verb[i] && i < 60) { vn[i]=c->Verb[i]; i++; }
    vn[i++]='-';
    { int j=0; while (c->Noun[j] && i < 63) vn[i++]=c->Noun[j++]; vn[i]=0; }
    if (owsh_streq(in, vn)) return 1;
    return 0;
}

static void cmd_help(void) {
    unsigned i;
    owsh_puts("OWRS (OpenWindows Rescue Shell) - PowerShell-styled restricted shell\r\n");
    owsh_puts("Commands (Verb-Noun):\r\n");
    for (i=0;i<sizeof(g_cmds)/sizeof(g_cmds[0]);i++) {
        owsh_puts("  "); owsh_puts(g_cmds[i].Name); owsh_puts("  - "); owsh_puts(g_cmds[i].Help); owsh_puts("\r\n");
    }
    owsh_puts("Aliases: help, ?, ps, who, uptime, spawn, start, pwd, exit, quit\r\n");
}

static void cmd_get_command(void) {
    unsigned i;
    owsh_puts("Name\tVerb\tNoun\tRestricted\r\n");
    for (i=0;i<sizeof(g_cmds)/sizeof(g_cmds[0]);i++) {
        owsh_puts(g_cmds[i].Name); owsh_puts("\t");
        owsh_puts(g_cmds[i].Verb); owsh_puts("\t");
        owsh_puts(g_cmds[i].Noun); owsh_puts("\t");
        owsh_puts(g_cmds[i].Restricted?"True":"False"); owsh_puts("\r\n");
    }
}

static void cmd_get_process(void) {
    owsh_puts("PID\tName\tState\r\n");
    owsh_puts("1\towinitv\tRunning\r\n");
    owsh_puts("?\towrs\tRunning\r\n");
    owsh_puts("CurrentPid\t"); owsh_put_u64((uint64_t)ow_gate_getpid()); owsh_puts("\r\n");
}

static void cmd_uptime(void) {
    uint64_t sec = g_ticks / 100u;
    owsh_puts("UptimeSeconds\t"); owsh_put_u64(sec); owsh_puts("\r\n");
}

static int ends_with_owx(const char *s) {
    int n=0,i=0; while(s[n]) n++; if(n<4) return 0; i=n-4;
    return owsh_char_eq(s[i],'.') && owsh_char_eq(s[i+1],'o') && owsh_char_eq(s[i+2],'w') && owsh_char_eq(s[i+3],'x');
}

static void cmd_start_process(OWSH_LINE *ln) {
    const char *name = owsh_get_named(ln, "Name");
    char buf[OWSH_LINE_MAX]; int n=0; const char *p; int64_t pid;
    if (!name || !name[0]) name = owsh_first_positional(ln);
    if (!name || !name[0]) { owsh_puts("Usage: Start-Process -Name <image.owx> (alias: spawn <image>)\r\n"); return; }
    p=name; while(*p==' ') p++;
    while(*p && *p!=' ' && n < (int)sizeof(buf)-5) buf[n++]=*p++;
    buf[n]=0;
    if (!ends_with_owx(buf)) { buf[n++]='.'; buf[n++]='o'; buf[n++]='w'; buf[n++]='x'; buf[n]=0; }
    pid = ow_gate_spawn(buf);
    if (pid < 0) { owsh_puts("Start-Process failed: "); owsh_puts(buf); owsh_puts("\r\n"); return; }
    owsh_puts("Started\t"); owsh_puts(buf); owsh_puts("\tPid\t"); owsh_put_u64((uint64_t)pid); owsh_puts("\r\n");
}

static void dispatch(OWSH_LINE *ln) {
    const char *cmd;
    if (!ln || ln->Argc <= 0) return;
    cmd = ln->Argv[0];
    if (owsh_streq(cmd, "help") || owsh_streq(cmd, "?") || cmd_is(cmd, &g_cmds[0])) { cmd_help(); return; }
    if (owsh_streq(cmd, "Get-Command")) { cmd_get_command(); return; }
    if (owsh_streq(cmd, "ps") || owsh_streq(cmd, "who") || cmd_is(cmd, &g_cmds[2])) { cmd_get_process(); return; }
    if (owsh_streq(cmd, "uptime") || cmd_is(cmd, &g_cmds[3])) { cmd_uptime(); return; }
    if (owsh_streq(cmd, "spawn") || owsh_streq(cmd, "start") || cmd_is(cmd, &g_cmds[4])) { cmd_start_process(ln); return; }
    if (owsh_streq(cmd, "pwd") || cmd_is(cmd, &g_cmds[5])) { owsh_puts("Path\t/\r\n"); return; }
    if (owsh_streq(cmd, "exit") || owsh_streq(cmd, "quit") || cmd_is(cmd, &g_cmds[6])) {
        owsh_puts("Exiting OWRS\r\n"); ow_gate_exit(); for(;;) ow_gate_yield();
    }
    owsh_puts("Unknown command: "); owsh_puts(cmd); owsh_puts("\r\n");
    owsh_puts("Use Get-Help.\r\n");
}

static void prompt(void) { owsh_puts("OWRS> "); }

static int read_line(void) {
    g_len = 0; prompt();
    for (;;) {
        int c = ow_gate_getc();
        if (c < 0) { g_ticks++; ow_gate_sleep(1); continue; }
        if (c == '\r' || c == '\n') { ow_gate_puts("\r\n"); g_line[g_len]=0; return 1; }
        if (c == 0x08 || c == 0x7F) { if (g_len>0) { g_len--; owsh_puts("\b \b"); } continue; }
        if (c == 0x03) { owsh_puts("^C\r\n"); g_len=0; g_line[0]=0; return 1; }
        if (c < 0x20) continue;
        if (g_len < OWSH_LINE_MAX - 1) { g_line[g_len++] = (char)c; ow_gate_putc((char)c); }
    }
}

int owrs_main(void);
int owrs_main(void) {
    OWSH_LINE ln;
    owsh_puts("\r\nOpenWindows Rescue Shell (OWRS) - PowerShell-styled\r\n");
    owsh_puts("Type Get-Help for commands.\r\n");
    for (;;) {
        if (read_line()) { owsh_parse_line(&ln, g_line); dispatch(&ln); }
    }
    return 0;
}
