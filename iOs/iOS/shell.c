/* ===================================================================
 *  shell.c  -  User-level command-line shell (uses only sys_* calls).
 *  Owner: Surban
 * =================================================================== */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <ctype.h>
#include "kernel.h"

static int shell_awaiting = 0;

static const struct {
    const char *name;
    int         type;
    const char *usage;
} KCMDS[] = {
    { "ps",     MSG_PS_REQ,     "ps [pid]                   list processes, or show one PCB in full" },
    { "top",    MSG_TOP_REQ,    "top                        one snapshot: processes, CPUs, memory, module" },
    { "time",   MSG_TIME_REQ,   "time                       uptime in ticks and seconds" },
    { "mem",    MSG_MEM_REQ,    "mem                        memory block usage" },
    { "spawn",  MSG_SPAWN_REQ,  "spawn <name> [n]           spawn scripted preset or custom burst task" },
    { "kill",   MSG_KILL_REQ,   "kill <pid>                 terminate a user process" },
    { "trace",  MSG_TRACE_REQ,  "trace [on|off|dump|N]      switch the log, dump it all, or the last N" },
    { "pause",  MSG_PAUSE_REQ,  "pause                      stop scheduling (shell stays responsive)" },
    { "step",   MSG_STEP_REQ,   "step [n]                   advance n ticks (default 1), then pause" },
    { "resume", MSG_RESUME_REQ, "resume                     return to free-running" },
    { "run",    MSG_RUN_REQ,    "run <module>               start a module as its own task" }
};
#define NKCMDS (sizeof(KCMDS) / sizeof(KCMDS[0]))

static void shell_prompt(void)
{
    fputs("iOS> ", stdout);
    fputs(sys_peek_line(), stdout);
}

static void shell_help(void)
{
    char   mods[64];
    size_t i;

    puts("Commands:");
    puts("  help                       show this list");
    puts("  clear                      clear the screen");
    for (i = 0; i < NKCMDS; i++) {
        printf("  %s\n", KCMDS[i].usage);
    }
    puts("  exit                       shut down iOS");
    sys_list_modules(mods, sizeof(mods));
    printf("Modules for 'run': %s\n", mods);
    puts("A running module adds its own commands (e.g. 'sched help').");
}

static void shell_execute(int self, char *input)
{
    char   full[CMD_MAX];
    char  *line = trim(input);
    char  *cmd  = line;
    char  *args = line;
    size_t i;
    int    pid;

    if (*line == '\0') return;
    snprintf(full, sizeof(full), "%s", line);

    while (*args && !isspace((unsigned char)*args)) args++;
    if (*args) {
        *args++ = '\0';
        while (isspace((unsigned char)*args)) args++;
    }

    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0)  { shell_help(); return; }
    if (strcmp(cmd, "clear") == 0) { system("cls"); return; }
    if (strcmp(cmd, "isiah") == 0) {
        FILE *fp = fopen("helpertext.txt", "r");
        char buf[256];
        if (fp) {
            while (fgets(buf, sizeof(buf), fp)) fputs(buf, stdout);
            putchar('\n');
            fclose(fp);
        } else {
            puts("error: file not found");
        }
        return;
    }

    for (i = 0; i < NKCMDS; i++) {
        if (strcmp(cmd, KCMDS[i].name) == 0) {
            if (sys_send(self, PID_KERNEL, KCMDS[i].type, args) < 0) {
                puts("error: kernel mailbox is full, try again");
            } else {
                shell_awaiting = 1;
            }
            return;
        }
    }

    pid = sys_lookup_command(cmd);
    if (pid > 0) {
        if (sys_send(self, pid, MSG_MODULE_CMD, full) < 0) {
            puts("error: module mailbox is full, try again");
        }
        return;
    }
    if (pid == 0) {
        printf("'%s' belongs to a module that is not running. Use: run <module>\n", cmd);
    } else {
        printf("Unknown command '%s'. Type 'help'.\n", cmd);
    }
}

void shell_task(int self)
{
    static int started = 0;
    Message m;
    char    line[CMD_MAX];
    int     activity = 0;

    if (!started) {
        started = 1;
        puts("iOS Mini-OS  -  type 'help' or '?' for commands");
        shell_prompt();
    }

    while (sys_recv(self, &m, 0)) {
        if (!shell_awaiting) putchar('\n');
        fputs(m.payload, stdout);
        if (m.length == 0 || m.payload[m.length - 1] != '\n') putchar('\n');
        shell_awaiting = 0;
        activity = 1;
    }

    if (sys_readline(line, sizeof(line))) {
        shell_execute(self, line);
        activity = 1;
    }

    if (activity && !shell_awaiting) shell_prompt();

    if (shell_awaiting) {
        sys_block(self, WF_MAILBOX);
    } else if (!activity) {
        sys_block(self, WF_KEYBOARD);
    }
}