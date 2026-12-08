/* ===================================================================
 *  main.c  -  iOS Mini-OS entry point, host loop, keyboard driver,
 *             kernel IPC request handler, and syscall layer.
 *  Owner: Surban (Project Lead / System Integrator)
 * =================================================================== */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <conio.h>
#include <windows.h>
#include "kernel.h"

int kernel_alive = 1;
int shell_pid    = 0;

static struct {
    char line[CMD_MAX];
    int  len;
    int  ready;
} kbd;

/* ------------------------------------------------------------------ */
/*  Shared String & Formatting Utilities                               */
/* ------------------------------------------------------------------ */
void bprintf(char *buf, size_t size, const char *fmt, ...)
{
    size_t  len = strlen(buf);
    va_list ap;

    if (len + 1 >= size) return;
    va_start(ap, fmt);
    vsnprintf(buf + len, size - len, fmt, ap);
    va_end(ap);
}

char *trim(char *s)
{
    char *end;
    while (isspace((unsigned char)*s)) s++;
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) *--end = '\0';
    return s;
}

static unsigned long now_ms(void)
{
    return (unsigned long)GetTickCount();
}

/* ------------------------------------------------------------------ */
/*  Keyboard Driver (non-blocking)                                     */
/* ------------------------------------------------------------------ */
static void kbd_poll(void)
{
    while (!kbd.ready && _kbhit()) {
        int ch = _getch();

        if (ch == 0 || ch == 0xE0) {
            (void)_getch();
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            putchar('\n');
            kbd.ready = 1;
            if (proc_pid_alive(shell_pid) &&
                pcb[shell_pid].state == STATE_BLOCKED &&
                pcb[shell_pid].waiting_for == WF_KEYBOARD) {
                proc_wake(&pcb[shell_pid]);
            }
        } else if (ch == 8 || ch == 127) {
            if (kbd.len > 0) {
                kbd.line[--kbd.len] = '\0';
                fputs("\b \b", stdout);
            }
        } else if (ch >= 32 && ch < 127 && kbd.len < CMD_MAX - 1) {
            kbd.line[kbd.len++] = (char)ch;
            kbd.line[kbd.len]   = '\0';
            putchar(ch);
        }
    }
}

/* ------------------------------------------------------------------ */
/*  Kernel Service Loop (processes IPC requests in PID 0's mailbox)    */
/* ------------------------------------------------------------------ */
static void handle_request(const Message *m)
{
    char out[MAX_PAYLOAD];
    int  n, pid;

    out[0] = '\0';
    switch (m->type) {

    case MSG_PS_REQ:    cmd_ps(m->payload, out, sizeof(out));    break;
    case MSG_TOP_REQ:   cmd_top(out, sizeof(out));               break;
    case MSG_TIME_REQ:  cmd_time(out, sizeof(out));              break;
    case MSG_MEM_REQ:   cmd_mem(out, sizeof(out));               break;
    case MSG_TRACE_REQ: cmd_trace(m->payload, out, sizeof(out)); break;
    case MSG_SPAWN_REQ: cmd_spawn(m->payload, out, sizeof(out)); break;
    case MSG_KILL_REQ:  cmd_kill(m->payload, out, sizeof(out));  break;

    case MSG_PAUSE_REQ:
        exec_mode  = EXEC_PAUSED;
        steps_left = 0;
        trace_log("kernel: PAUSED");
        bprintf(out, sizeof(out), "paused at tick %lu  ('step [n]' or 'resume')",
                timer_get_ticks());
        break;

    case MSG_RESUME_REQ:
        exec_mode  = EXEC_RUNNING;
        steps_left = 0;
        trace_log("kernel: RESUMED");
        bprintf(out, sizeof(out), "resumed (free-running)");
        break;

    case MSG_STEP_REQ:
        n = atoi(m->payload);
        if (n < 1) n = 1;
        steps_left = n;
        exec_mode  = EXEC_STEPPING;
        trace_log("kernel: STEP %d", n);
        bprintf(out, sizeof(out), "stepping %d tick(s) from tick %lu ...",
                n, timer_get_ticks());
        break;

    case MSG_RUN_REQ: {
        Module *mod = module_find(m->payload);
        if (!mod) {
            char list[64];
            module_list(list, sizeof(list));
            bprintf(out, sizeof(out), "run: unknown module '%s'. available: %s",
                    m->payload, list);
        } else if (proc_pid_alive(mod->pid)) {
            bprintf(out, sizeof(out), "run: %s is already running as pid %d",
                    mod->name, mod->pid);
        } else {
            pid = proc_create(mod->name, mod->entry, 0, 0, 1);
            if (pid == PROC_ERR_NOMEM) {
                bprintf(out, sizeof(out), "run: out of memory (no free block for %s)", mod->name);
            } else if (pid < 0) {
                bprintf(out, sizeof(out), "run: process table full");
            } else {
                mod->pid = pid;
                bprintf(out, sizeof(out),
                        "started module '%s' as pid %d. Its commands start with '%s' (try '%s help')",
                        mod->name, pid, mod->command, mod->command);
            }
        }
        break;
    }

    case MSG_SHUTDOWN_REQ:
        kernel_alive = 0;
        return;

    case MSG_TRACE_LOG:
        if (m->sender > 0 && m->sender < MAX_PROCS) {
            trace_log("[%s] %s", pcb[m->sender].name, m->payload);
        }
        return;

    case MSG_TOP_REPLY:
        snprintf(module_metrics, sizeof(module_metrics), "%.127s", m->payload);
        return;

    default:
        bprintf(out, sizeof(out), "kernel: unknown request type %d", m->type);
        break;
    }

    ipc_reply(m->sender, out);
}

static void kernel_service(void)
{
    Message m;
    while (mb_pop(&mbox[PID_KERNEL], &m)) {
        handle_request(&m);
    }
}

/* ------------------------------------------------------------------ */
/*  SYSCALL LAYER (the ONLY kernel functions user tasks may call)      */
/* ------------------------------------------------------------------ */
void sys_block(int self, WaitFor why)
{
    pcb[self].waiting_for = why;
    proc_set_state(&pcb[self], STATE_BLOCKED);
}

int sys_send(int self, int to, int type, const char *text)
{
    return ipc_send_text(self, to, type, text);
}

int sys_recv(int self, Message *out, int block)
{
    if (mb_pop(&mbox[self], out)) return 1;
    if (block) sys_block(self, WF_MAILBOX);
    return 0;
}

void sys_exit(int self)
{
    proc_terminate(self);
}

int sys_readline(char *buf, size_t size)
{
    if (!kbd.ready) return 0;
    snprintf(buf, size, "%s", kbd.line);
    kbd.len     = 0;
    kbd.line[0] = '\0';
    kbd.ready   = 0;
    return 1;
}

const char *sys_peek_line(void)
{
    return kbd.line;
}

int sys_lookup_command(const char *word)
{
    Module *m = module_find(word);
    if (!m) return -1;
    return proc_pid_alive(m->pid) ? m->pid : 0;
}

void sys_list_modules(char *buf, size_t size)
{
    module_list(buf, size);
}

/* ------------------------------------------------------------------ */
/*  Boot & Main Hardware Simulation Loop                               */
/* ------------------------------------------------------------------ */
static void kernel_boot(void)
{
    mem_init();
    proc_table_init();
    timer_init();
    sched_init();

    trace_log("boot: iOS kernel starting");
    
    module_register("sched", sched_mod_task, "sched");
    /* Spawn shell as a system task */
    shell_pid = proc_create("shell", shell_task, PF_SYSTEM, 0, 0);
}

int main(void)
{
    unsigned long last_tick_ms = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    kernel_boot();
    boot_splash(1);
    sched_service_system_tasks();

    while (kernel_alive) {
        kbd_poll();
        sched_service_system_tasks();
        kernel_service();

        if (exec_mode == EXEC_RUNNING) {
            unsigned long now = now_ms();
            if (now - last_tick_ms >= TICK_MS) {
                last_tick_ms = now;
                sched_tick();
            }
        } else if (exec_mode == EXEC_STEPPING) {
            sched_tick();
        }

        Sleep(HOST_CYCLE_MS);
    }

    printf("iOS halted at tick %lu.\n", timer_get_ticks());
    return 0;
}