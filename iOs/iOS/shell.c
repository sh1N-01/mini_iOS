/* shell.c - interactive user shell using sys_* syscalls */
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

static int kernel_cmd_type(const char *cmd)
{
    if (strcmp(cmd, "ps") == 0)
    {
        return MSG_PS_REQ;
    }

    else if (strcmp(cmd, "top") == 0)
    {
        return MSG_TOP_REQ;
    }

    else if (strcmp(cmd, "time") == 0)
    {
        return MSG_TIME_REQ;
    }

    else if (strcmp(cmd, "mem") == 0)
    {
        return MSG_MEM_REQ;
    }

    else if (strcmp(cmd, "spawn") == 0)
    {
        return MSG_SPAWN_REQ;
    }

    else if (strcmp(cmd, "kill") == 0)
    {
        return MSG_KILL_REQ;
    }

    else if (strcmp(cmd, "trace") == 0)
    {
        return MSG_TRACE_REQ;
    }

    else if (strcmp(cmd, "pause") == 0)
    {
        return MSG_PAUSE_REQ;
    }

    else if (strcmp(cmd, "step") == 0)
    {
        return MSG_STEP_REQ;
    }

    else if (strcmp(cmd, "resume") == 0)
    {
        return MSG_RESUME_REQ;
    }

    else if (strcmp(cmd, "run") == 0)
    {
        return MSG_RUN_REQ;
    }

    return -1;
}

static void shell_prompt(void)
{
    fputs("iOS> ", stdout);
    fputs(sys_peek_line(), stdout);
}

static void shell_help(void)
{
    char mods[64];

    puts("Commands:");
    puts("  help                       show this list");
    puts("  clear                      clear the screen");
    puts("  ps [pid]                   list processes, or show one PCB in full");
    puts("  top                        one snapshot: processes, CPUs, memory, module");
    puts("  time                       uptime in ticks and seconds");
    puts("  mem                        memory block usage");
    puts("  spawn <name> [n]           spawn scripted preset or custom burst task");
    puts("  kill <pid>                 terminate a user process");
    puts("  trace [on|off|dump|N]      switch the log, dump it all, or the last N");
    puts("  pause                      stop scheduling (shell stays responsive)");
    puts("  step [n]                   advance n ticks (default 1), then pause");
    puts("  resume                     return to free-running");
    puts("  run <module>               start a module as its own task");
    puts("  exit                       shut down iOS");

    sys_list_modules(mods, sizeof(mods));
    printf("Modules for 'run': %s\n", mods);
    puts("A running module adds its own commands (e.g. 'sched help').");
}

static void shell_execute(int self, char *input)
{
    char full[CMD_MAX];
    char *line = trim(input);
    char *cmd = line;
    char *args = line;
    int req_type, pid;

    if (*line == '\0')
    {
        return;
    }
    snprintf(full, sizeof(full), "%s", line);

    while (*args && !isspace((unsigned char)*args))
    {
        args++;
    }

    if (*args)
    {
        *args++ = '\0';
        while (isspace((unsigned char)*args))
        {
            args++;
        }
    }

    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0)
    {
        shell_help();
        return;
    }

    if (strcmp(cmd, "clear") == 0)
    {
        system("cls");
        return;
    }

    if (strcmp(cmd, "exit") == 0)
    {
        puts("Processing shutdown sequence...\n\n");
        boot_splash(0);
        sys_send(self, PID_KERNEL, MSG_SHUTDOWN_REQ, "");
        shell_awaiting = 1;
        return;
    }

    if (strcmp(cmd, "isiah") == 0)
    {
        FILE *fp = fopen("helpertext.txt", "r");
        char buf[256];

        if (fp)
        {
            while (fgets(buf, sizeof(buf), fp))
            {
                fputs(buf, stdout);
            }
            putchar('\n');
            fclose(fp);
        }

        else
        {
            puts("error: file not found");
        }
        return;
    }

    req_type = kernel_cmd_type(cmd);
    if (req_type >= 0)
    {
        if (sys_send(self, PID_KERNEL, req_type, args) < 0)
        {
            puts("error: kernel mailbox is full, try again");
        }

        else
        {
            shell_awaiting = 1;
        }
        return;
    }

    pid = sys_lookup_command(cmd);
    if (pid > 0)
    {
        if (sys_send(self, pid, MSG_MODULE_CMD, full) < 0)
        {
            puts("error: module mailbox is full, try again");
        }
        return;
    }

    if (pid == 0)
    {
        printf("'%s' belongs to a module that is not running. Use: run <module>\n", cmd);
    }

    else
    {
        printf("Unknown command '%s'. Type 'help'.\n", cmd);
    }
}

void shell_task(int self)
{
    static int started = 0;
    Message m;
    char line[CMD_MAX];
    int activity = 0;

    if (!started)
    {
        started = 1;
        puts("iOS Mini-OS  -  type 'help' or '?' for commands");
        shell_prompt();
    }

    while (sys_recv(self, &m, 0))
    {
        if (!shell_awaiting)
        {
            putchar('\n');
        }
        fputs(m.payload, stdout);
        if (m.length == 0 || m.payload[m.length - 1] != '\n')
        {
            putchar('\n');
        }
        shell_awaiting = 0;
        activity = 1;
    }

    if (sys_readline(line, sizeof(line)))
    {
        shell_execute(self, line);
        activity = 1;
    }

    if (activity && !shell_awaiting)
    {
        shell_prompt();
    }

    if (shell_awaiting)
    {
        sys_block(self, WF_MAILBOX);
    }

    else if (!activity)
    {
        sys_block(self, WF_KEYBOARD);
    }
}