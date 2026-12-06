/* ===================================================================
 *  main.c  -  iOS Mini-OS
 *  Kernel entry point, tick loop, console, shell task, module hook.
 *  Owner: Surban (Project Lead / System Integrator)
 *
 *  BUILD (MinGW / Dev-C++):  gcc -Wall -Wextra -static main.c -o ios.exe
 *  BUILD (Visual Studio)  :  Compile as C, /W4, Runtime Library /MT
 *  Windows only (uses conio.h and windows.h).
 *
 *  HOW THE PIECES FIT
 *  ------------------
 *  - The "hardware" is main(): every pass of its loop is one HOST CYCLE.
 *      1. kbd_poll()              keyboard driver (non-blocking, echoes)
 *      2. service_system_tasks()  runs the shell if it has work
 *      3. kernel_service()        kernel answers requests in its mailbox
 *      4. kernel_tick()           one unit of SIMULATED time, only when
 *                                 RUNNING (or STEPPING); not when PAUSED
 *  - A TICK admits NEW processes, then lets each virtual CPU in turn
 *    pick the next READY process (Round Robin) and run it for one step.
 *  - The shell is a "system task": it runs on every host cycle that it
 *    has work, even while PAUSED, so you can always type 'resume'.
 *    It does not consume ticks.
 *  - Modules (e.g. the scheduler) are normal tasks: they are scheduled
 *    by ticks, so 'pause' freezes them and 'step' advances them.
 *  - User-level code (shell, modules) must ONLY use the sys_* functions
 *    and IPC messages. Never touch pcb[], mbox[] or kbd directly there.
 *
 *  WHO REPLACES WHAT (the stubs are marked TODO)
 *  ---------------------------------------------
 *  Paranaque : process table / scripted tasks / RR scheduler (sections
 *              "Process table" and "Tick"), ps, time
 *  Yee       : memory manager (mem), trace log, top, pause/step/resume,
 *              mailboxes (section "Mailboxes"), per-CPU structures
 *  Longcob / Japos : the scheduling module (replace sched_module_task)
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
#include "common.h"

#define CMD_MAX        128                   /* longest command line      */
#define TICK_MS        (1000 / TICK_RATE_HZ) /* milliseconds per tick     */
#define HOST_CYCLE_MS  10                    /* main-loop pacing          */
#define MAX_MODULES    8
#define TRACE_SIZE     64                    /* events kept in the log    */
#define TRACE_LINE     96
#define PF_SYSTEM      0x1                   /* PCB flag: system task     */

/* ------------------------------------------------------------------ */
/*  Types                                                              */
/* ------------------------------------------------------------------ */
typedef enum { STATE_FREE, STATE_NEW, STATE_READY, STATE_RUNNING,
               STATE_BLOCKED, STATE_EXIT } ProcState;
typedef enum { WF_NONE, WF_MAILBOX, WF_KEYBOARD } WaitFor;
typedef enum { EXEC_RUNNING, EXEC_PAUSED, EXEC_STEPPING } ExecMode;

static const char *const state_str[] = { "FREE", "NEW", "READY", "RUNNING",
                                         "BLOCKED", "EXIT" };
static const char *const wait_str[]  = { "-", "MAILBOX", "KEYBOARD" };
static const char *const mode_str[]  = { "RUNNING", "PAUSED", "STEPPING" };

typedef void (*TaskFn)(int self);   /* a task = one step per dispatch */

typedef struct {                    /* Process Control Block */
    int           pid;
    char          name[NAME_LEN];
    ProcState     state;
    WaitFor       waiting_for;      /* what a BLOCKED process waits on  */
    unsigned long cpu_ticks;        /* ticks this process has run       */
    int           flags;            /* PF_SYSTEM                        */
    TaskFn        entry;            /* NULL = scripted process          */
    int           burst_left;       /* scripted process: ticks to go    */
    int           mem_blocks;       /* TODO(Yee): blocks held           */
} Pcb;

typedef struct {                    /* per-process mailbox (ring buffer) */
    Message q[MAILBOX_SIZE];
    int     head;
    int     count;
} Mailbox;

typedef struct {                    /* one virtual CPU */
    Pcb          *current;
    unsigned long busy_ticks;
    unsigned long total_ticks;
} Cpu;

typedef struct {                    /* module registry entry */
    const char *name;               /* what you type after 'run'        */
    TaskFn      entry;              /* the module's task function       */
    const char *command;            /* first word of the module's cmds  */
    int         pid;                /* 0 = not running                  */
} Module;

/* ------------------------------------------------------------------ */
/*  Kernel state                                                       */
/* ------------------------------------------------------------------ */
static Pcb      pcb[MAX_PROCS];
static Mailbox  mbox[MAX_PROCS];
static Cpu      cpus[NUM_CPUS];
static Module   modules[MAX_MODULES];
static int      module_count;

static unsigned long system_ticks;
static ExecMode      exec_mode = EXEC_RUNNING;
static int           steps_left;
static int           kernel_alive = 1;
static int           rr_last;           /* last PID picked by Round Robin */
static int           shell_pid;
static char          module_metrics[128];   /* module's line in top      */

static char          trace_buf[TRACE_SIZE][TRACE_LINE];
static unsigned long trace_count;
static int           trace_enabled = 1;

static struct { char line[CMD_MAX]; int len; int ready; } kbd; /* driver */

/* ------------------------------------------------------------------ */
/*  Small utilities                                                    */
/* ------------------------------------------------------------------ */
static void trace_log(const char *fmt, ...)      /* TODO(Yee): own this */
{
    char    text[TRACE_LINE - 12];
    va_list ap;

    if (!trace_enabled) return;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    snprintf(trace_buf[trace_count % TRACE_SIZE], TRACE_LINE,
             "[%5lu] %s", system_ticks, text);
    trace_count++;
}

/* append formatted text to buf (never overflows) */
static void bprintf(char *buf, size_t size, const char *fmt, ...)
{
    size_t  len = strlen(buf);
    va_list ap;

    if (len + 1 >= size) return;
    va_start(ap, fmt);
    vsnprintf(buf + len, size - len, fmt, ap);
    va_end(ap);
}

static char *trim(char *s)
{
    char *end;
    while (isspace((unsigned char)*s)) s++;
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) *--end = '\0';
    return s;
}

static unsigned long now_ms(void)       /* wall-clock milliseconds */
{
    return (unsigned long)GetTickCount();
}

/* ------------------------------------------------------------------ */
/*  Process table  (TODO(Parañaque): extend / replace)                 */
/* ------------------------------------------------------------------ */
static int pid_alive(int pid)
{
    return pid > 0 && pid < MAX_PROCS &&
           pcb[pid].state != STATE_FREE && pcb[pid].state != STATE_EXIT;
}

/* every state change goes through here so the trace shows WHY.
 * READY<->RUNNING is logged by the dispatcher instead, and system
 * tasks are skipped so the shell does not flood the log. */
static void set_state(Pcb *p, ProcState s)
{
    if (!(p->flags & PF_SYSTEM)) {
        if (s == STATE_BLOCKED)
            trace_log("pid %d (%s): %s -> BLOCKED, waiting for %s",
                      p->pid, p->name, state_str[p->state],
                      wait_str[p->waiting_for]);
        else
            trace_log("pid %d (%s): %s -> %s",
                      p->pid, p->name, state_str[p->state], state_str[s]);
    }
    p->state = s;
}

static void wake(Pcb *p)
{
    p->waiting_for = WF_NONE;
    set_state(p, STATE_READY);
}

/* ------------------------------------------------------------------ */
/*  Mailboxes + message delivery  (TODO(Yee): own this)                */
/* ------------------------------------------------------------------ */
static int mb_push(Mailbox *mb, const Message *m)
{
    if (mb->count >= MAILBOX_SIZE) return -1;
    mb->q[(mb->head + mb->count) % MAILBOX_SIZE] = *m;
    mb->count++;
    return 0;
}

static int mb_pop(Mailbox *mb, Message *m)
{
    if (mb->count == 0) return 0;
    *m = mb->q[mb->head];
    mb->head = (mb->head + 1) % MAILBOX_SIZE;
    mb->count--;
    return 1;
}

/* put a message in the receiver's mailbox; wake it if it was waiting */
static int deliver(Message *m)
{
    Pcb *r;

    if (m->receiver < 0 || m->receiver >= MAX_PROCS) return -1;
    if (m->receiver != PID_KERNEL && !pid_alive(m->receiver)) return -1;

    m->tick = system_ticks;
    if (mb_push(&mbox[m->receiver], m) < 0) {
        trace_log("mailbox of pid %d full: dropped msg type %d",
                  m->receiver, m->type);
        return -1;
    }
    if (m->receiver != PID_KERNEL) {
        r = &pcb[m->receiver];
        if (r->state == STATE_BLOCKED &&
            (r->waiting_for == WF_MAILBOX || r->waiting_for == WF_KEYBOARD))
            wake(r);
    }
    return 0;
}

static int send_text(int from, int to, int type, const char *text)
{
    Message m;

    memset(&m, 0, sizeof m);
    m.type     = type;
    m.sender   = from;
    m.receiver = to;
    strncpy(m.payload, text, MAX_PAYLOAD - 1);
    m.length   = (int)strlen(m.payload);
    return deliver(&m);
}

static void reply(int to, const char *text)
{
    send_text(PID_KERNEL, to, MSG_REPLY, text);
}

/* ------------------------------------------------------------------ */
/*  Module registry  =  THE MODULE HOOK (Req 8)                        */
/*                                                                     */
/*  To add a module:                                                   */
/*    1. write   void my_task(int self)   (one step per dispatch)      */
/*    2. call    module_register("name", my_task, "cmdword");          */
/*       in kernel_boot()                                              */
/*  'run name' then creates it as its own process with its own PCB     */
/*  and mailbox; any shell line starting with 'cmdword' is forwarded   */
/*  to it as a MSG_MODULE_CMD message.                                 */
/* ------------------------------------------------------------------ */
static int module_register(const char *name, TaskFn entry, const char *command)
{
    if (module_count >= MAX_MODULES) return -1;
    modules[module_count].name    = name;
    modules[module_count].entry   = entry;
    modules[module_count].command = command;
    modules[module_count].pid     = 0;
    module_count++;
    return 0;
}

static Module *module_find(const char *name)
{
    int i;
    for (i = 0; i < module_count; i++)
        if (strcmp(modules[i].name, name) == 0) return &modules[i];
    return NULL;
}

static void module_list(char *buf, size_t size)
{
    int i;
    buf[0] = '\0';
    for (i = 0; i < module_count; i++)
        bprintf(buf, size, "%s%s", i ? ", " : "", modules[i].name);
}

/* ------------------------------------------------------------------ */
/*  Create / terminate                                                 */
/* ------------------------------------------------------------------ */
static int kernel_create(const char *name, TaskFn entry, int flags, int burst)
{
    int pid;

    for (pid = 1; pid < MAX_PROCS; pid++)
        if (pcb[pid].state == STATE_FREE || pcb[pid].state == STATE_EXIT)
            break;
    if (pid == MAX_PROCS) return -1;

    memset(&pcb[pid], 0, sizeof(Pcb));
    memset(&mbox[pid], 0, sizeof(Mailbox));
    pcb[pid].pid        = pid;
    pcb[pid].entry      = entry;
    pcb[pid].flags      = flags;
    pcb[pid].burst_left = burst;
    strncpy(pcb[pid].name, name, NAME_LEN - 1);
    /* system tasks start READY; user tasks are NEW until the next tick */
    pcb[pid].state = (flags & PF_SYSTEM) ? STATE_READY : STATE_NEW;
    trace_log("create pid %d (%s)", pid, pcb[pid].name);
    return pid;
}

static void kernel_terminate(int pid)
{
    int i;

    set_state(&pcb[pid], STATE_EXIT);
    pcb[pid].waiting_for = WF_NONE;
    memset(&mbox[pid], 0, sizeof(Mailbox));
    for (i = 0; i < module_count; i++)      /* forget a dead module's PID */
        if (modules[i].pid == pid) modules[i].pid = 0;
}

/* ------------------------------------------------------------------ */
/*  Keyboard driver (what a keyboard interrupt handler would do)       */
/*  Echoes characters and builds one line; never blocks.               */
/* ------------------------------------------------------------------ */
static void kbd_poll(void)
{
    while (!kbd.ready && _kbhit()) {
        int ch = _getch();

        if (ch == 0 || ch == 0xE0) {          /* arrow / function key */
            (void)_getch();
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            putchar('\n');
            kbd.ready = 1;
            if (pid_alive(shell_pid) &&
                pcb[shell_pid].state == STATE_BLOCKED &&
                pcb[shell_pid].waiting_for == WF_KEYBOARD)
                wake(&pcb[shell_pid]);
        } else if (ch == 8 || ch == 127) {    /* backspace */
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
/*  Kernel commands: each builds its reply text in 'out'               */
/* ------------------------------------------------------------------ */
static void bar(char *dst, size_t size, int pct)
{
    char b[11];
    int  i, fill = pct / 10;

    for (i = 0; i < 10; i++) b[i] = (i < fill) ? '#' : '.';
    b[10] = '\0';
    snprintf(dst, size, "[%s] %3d%%", b, pct);
}

static void cmd_ps(const char *arg, char *out, size_t size)
{
    int i;

    if (*arg) {                                   /* ps <pid> */
        int pid = atoi(arg);
        const Pcb *p;

        if (pid < 1 || pid >= MAX_PROCS || pcb[pid].state == STATE_FREE) {
            bprintf(out, size, "ps: no process with pid '%s'", arg);
            return;
        }
        p = &pcb[pid];
        bprintf(out, size,
                "PID         : %d\nName        : %s\nState       : %s\n"
                "Waiting for : %s\nCPU ticks   : %lu\n",
                p->pid, p->name, state_str[p->state],
                wait_str[p->waiting_for], p->cpu_ticks);
        if (p->entry)
            bprintf(out, size, "Entry point : %p\n", (void *)p->entry);
        else
            bprintf(out, size, "Entry point : (scripted, %d ticks left)\n",
                    p->burst_left);
        bprintf(out, size,
                "Mailbox len : %d/%d\nMemory held : %d block(s)  [TODO Yee]",
                mbox[pid].count, MAILBOX_SIZE, p->mem_blocks);
        return;
    }

    bprintf(out, size, "PID  NAME             STATE    WAITING   TICKS\n");
    for (i = 1; i < MAX_PROCS; i++)
        if (pcb[i].state != STATE_FREE)
            bprintf(out, size, "%3d  %-15s  %-8s %-9s %5lu\n",
                    pcb[i].pid, pcb[i].name, state_str[pcb[i].state],
                    wait_str[pcb[i].waiting_for], pcb[i].cpu_ticks);
}

static void cmd_top(char *out, size_t size)          /* TODO(Yee): extend */
{
    int  i, c, pct;
    char b[32];

    bprintf(out, size, "=== iOS top ===  tick %lu (%.1f s)  mode: %s  CPUs: %d\n\n",
            system_ticks, (double)system_ticks / TICK_RATE_HZ,
            mode_str[exec_mode], NUM_CPUS);

    bprintf(out, size, "PROCESSES\n  PID  NAME             STATE    TICKS\n");
    for (i = 1; i < MAX_PROCS; i++)
        if (pcb[i].state != STATE_FREE)
            bprintf(out, size, "  %3d  %-15s  %-8s %5lu\n", pcb[i].pid,
                    pcb[i].name, state_str[pcb[i].state], pcb[i].cpu_ticks);

    bprintf(out, size, "\nCPUS\n");
    for (c = 0; c < NUM_CPUS; c++) {
        pct = cpus[c].total_ticks
                ? (int)(cpus[c].busy_ticks * 100 / cpus[c].total_ticks) : 0;
        bar(b, sizeof b, pct);
        bprintf(out, size, "  cpu%d %s  last ran: %s\n", c, b,
                cpus[c].current ? cpus[c].current->name : "idle");
    }

    bprintf(out, size, "\nMEMORY\n  total/used/free blocks: [TODO Yee]\n");
    bprintf(out, size, "\nMODULE\n  %s\n",
            module_metrics[0] ? module_metrics : "(no metrics reported yet)");
}

static void cmd_trace(const char *arg, char *out, size_t size)
{
    unsigned long n = 10, avail, first, i;

    if (strcmp(arg, "on") == 0)  { trace_enabled = 1; bprintf(out, size, "trace on");  return; }
    if (strcmp(arg, "off") == 0) { trace_enabled = 0; bprintf(out, size, "trace off"); return; }
    if (*arg && atoi(arg) > 0) n = (unsigned long)atoi(arg);
    if (n > 40) n = 40;                           /* keeps the reply small */

    avail = trace_count < TRACE_SIZE ? trace_count : TRACE_SIZE;
    if (n > avail) n = avail;
    first = trace_count - n;
    bprintf(out, size, "trace (%s): last %lu of %lu events\n",
            trace_enabled ? "on" : "off", n, trace_count);
    for (i = first; i < trace_count; i++)
        bprintf(out, size, "%s\n", trace_buf[i % TRACE_SIZE]);
}

/* ------------------------------------------------------------------ */
/*  Kernel service loop: answer every request waiting in PID 0's box   */
/* ------------------------------------------------------------------ */
static void handle_request(const Message *m)
{
    char out[MAX_PAYLOAD];
    int  n, pid;

    out[0] = '\0';
    switch (m->type) {

    case MSG_PS_REQ:   cmd_ps(m->payload, out, sizeof out);  break;
    case MSG_TOP_REQ:  cmd_top(out, sizeof out);             break;
    case MSG_TRACE_REQ: cmd_trace(m->payload, out, sizeof out); break;

    case MSG_TIME_REQ:
        bprintf(out, sizeof out, "uptime: %lu ticks = %.1f s   (TICK_RATE_HZ = %d)",
                system_ticks, (double)system_ticks / TICK_RATE_HZ, TICK_RATE_HZ);
        break;

    case MSG_MEM_REQ:
        bprintf(out, sizeof out, "mem: not implemented yet  [TODO Yee: fixed-block manager]");
        break;

    case MSG_PAUSE_REQ:
        exec_mode = EXEC_PAUSED;
        steps_left = 0;
        trace_log("kernel: PAUSED");
        bprintf(out, sizeof out, "paused at tick %lu  ('step [n]' or 'resume')", system_ticks);
        break;

    case MSG_RESUME_REQ:
        exec_mode = EXEC_RUNNING;
        steps_left = 0;
        trace_log("kernel: RESUMED");
        bprintf(out, sizeof out, "resumed (free-running)");
        break;

    case MSG_STEP_REQ:
        n = atoi(m->payload);
        if (n < 1) n = 1;
        steps_left = n;
        exec_mode  = EXEC_STEPPING;
        trace_log("kernel: STEP %d", n);
        bprintf(out, sizeof out, "stepping %d tick(s) from tick %lu ...", n, system_ticks);
        break;

    case MSG_SPAWN_REQ: {                         /* TODO(Parañaque): script format */
        char name[NAME_LEN];
        int  burst = 5;
        if (sscanf(m->payload, "%15s %d", name, &burst) < 1) {
            bprintf(out, sizeof out, "usage: spawn <name> [burst_ticks]");
            break;
        }
        if (burst < 1) burst = 5;
        pid = kernel_create(name, NULL, 0, burst);
        if (pid < 0)
            bprintf(out, sizeof out, "spawn: process table full");
        else
            bprintf(out, sizeof out, "spawned pid %d (%s), needs %d CPU ticks (NEW until next tick)",
                    pid, name, burst);
        break;
    }

    case MSG_KILL_REQ:
        pid = atoi(m->payload);
        if (!pid_alive(pid))
            bprintf(out, sizeof out, "kill: no live process '%s'", m->payload);
        else if (pcb[pid].flags & PF_SYSTEM)
            bprintf(out, sizeof out, "kill: pid %d is a system task and cannot be killed", pid);
        else {
            kernel_terminate(pid);
            bprintf(out, sizeof out, "killed pid %d (%s)", pid, pcb[pid].name);
        }
        break;

    case MSG_RUN_REQ: {
        Module *mod = module_find(m->payload);
        if (!mod) {
            char list[64];
            module_list(list, sizeof list);
            bprintf(out, sizeof out, "run: unknown module '%s'. available: %s",
                    m->payload, list);
        } else if (pid_alive(mod->pid)) {
            bprintf(out, sizeof out, "run: %s is already running as pid %d",
                    mod->name, mod->pid);
        } else {
            pid = kernel_create(mod->name, mod->entry, 0, 0);
            if (pid < 0) {
                bprintf(out, sizeof out, "run: process table full");
            } else {
                mod->pid = pid;
                bprintf(out, sizeof out,
                        "started module '%s' as pid %d. Its commands start with '%s' (try '%s help')",
                        mod->name, pid, mod->command, mod->command);
            }
        }
        break;
    }

    case MSG_SHUTDOWN_REQ:
        kernel_alive = 0;
        return;                                   /* no reply needed */

    case MSG_TRACE_LOG:                           /* module -> kernel */
        if (m->sender > 0 && m->sender < MAX_PROCS)
            trace_log("[%s] %s", pcb[m->sender].name, m->payload);
        return;

    case MSG_TOP_REPLY:                           /* module -> kernel */
        snprintf(module_metrics, sizeof module_metrics, "%.127s", m->payload);
        return;

    default:
        bprintf(out, sizeof out, "kernel: unknown request type %d", m->type);
        break;
    }
    reply(m->sender, out);
}

static void kernel_service(void)
{
    Message m;
    while (mb_pop(&mbox[PID_KERNEL], &m))
        handle_request(&m);
}

/* ------------------------------------------------------------------ */
/*  Tick + Round Robin dispatcher  (TODO(Parañaque): own this)         */
/* ------------------------------------------------------------------ */
/* next READY user process after rr_last, wrapping around; skips PID 0
 * and system tasks. Processes already picked this tick are RUNNING, so
 * two CPUs never pick the same one. */
static Pcb *pick_next(void)
{
    int i, idx;

    for (i = 1; i <= MAX_PROCS; i++) {
        idx = (rr_last + i) % MAX_PROCS;
        if (idx == 0) continue;
        if (pcb[idx].state == STATE_READY && !(pcb[idx].flags & PF_SYSTEM)) {
            rr_last = idx;
            return &pcb[idx];
        }
    }
    return NULL;
}

static void kernel_tick(void)
{
    int i, c;

    system_ticks++;

    for (i = 1; i < MAX_PROCS; i++)               /* 1. admit NEW processes */
        if (pcb[i].state == STATE_NEW) set_state(&pcb[i], STATE_READY);

    for (c = 0; c < NUM_CPUS; c++) {              /* 2. last tick's runners */
        if (cpus[c].current && cpus[c].current->state == STATE_RUNNING)
            cpus[c].current->state = STATE_READY; /*    go back to READY    */
        cpus[c].current = NULL;
    }

    for (c = 0; c < NUM_CPUS; c++) {              /* 3. each CPU in turn    */
        Pcb *p = pick_next();

        cpus[c].total_ticks++;
        if (!p) continue;                         /*    idle tick           */

        p->state = STATE_RUNNING;
        p->cpu_ticks++;
        cpus[c].busy_ticks++;
        cpus[c].current = p;
        trace_log("cpu%d runs pid %d (%s)", c, p->pid, p->name);

        if (p->entry) {
            p->entry(p->pid);                     /* native task: one step  */
        } else if (--p->burst_left <= 0) {        /* scripted: burn 1 tick  */
            trace_log("pid %d (%s) finished its burst", p->pid, p->name);
            kernel_terminate(p->pid);
        }
    }

    if (exec_mode == EXEC_STEPPING && --steps_left <= 0) {   /* 4. step done */
        char note[64];
        steps_left = 0;
        exec_mode  = EXEC_PAUSED;
        trace_log("kernel: step complete, PAUSED");
        snprintf(note, sizeof note, "[kernel] paused at tick %lu", system_ticks);
        send_text(PID_KERNEL, shell_pid, MSG_REPLY, note);
    }
}

/* system tasks (the shell) run whenever they are READY, tick or no tick */
static void service_system_tasks(void)
{
    int i;

    for (i = 1; i < MAX_PROCS; i++) {
        Pcb *p = &pcb[i];
        if ((p->flags & PF_SYSTEM) && p->state == STATE_READY) {
            p->state = STATE_RUNNING;
            p->entry(p->pid);
            if (p->state == STATE_RUNNING) p->state = STATE_READY;
        }
    }
}

/* ================================================================== */
/*  SYSCALL LAYER  -  the ONLY kernel functions user tasks may call    */
/* ================================================================== */
void sys_block(int self, WaitFor why)
{
    pcb[self].waiting_for = why;
    set_state(&pcb[self], STATE_BLOCKED);
}

int sys_send(int self, int to, int type, const char *text)
{
    return send_text(self, to, type, text);
}

/* returns 1 and fills *out if a message was waiting.  If the mailbox is
 * empty and block != 0, the caller is marked BLOCKED (waiting for MAILBOX)
 * and should simply return from its step. */
int sys_recv(int self, Message *out, int block)
{
    if (mb_pop(&mbox[self], out)) return 1;
    if (block) sys_block(self, WF_MAILBOX);
    return 0;
}

void sys_exit(int self)
{
    kernel_terminate(self);
}

int sys_readline(char *buf, size_t size)
{
    if (!kbd.ready) return 0;
    snprintf(buf, size, "%s", kbd.line);
    kbd.len = 0;
    kbd.line[0] = '\0';
    kbd.ready = 0;
    return 1;
}

const char *sys_peek_line(void)                   /* half-typed input */
{
    return kbd.line;
}

/* -1 = not a module command, 0 = module known but not running, >0 = its PID */
int sys_lookup_command(const char *word)
{
    int i;
    for (i = 0; i < module_count; i++)
        if (strcmp(modules[i].command, word) == 0)
            return pid_alive(modules[i].pid) ? modules[i].pid : 0;
    return -1;
}

void sys_list_modules(char *buf, size_t size)
{
    module_list(buf, size);
}

/* ================================================================== */
/*  USER-LEVEL TASK 1: THE SHELL   (only sys_* calls from here down)   */
/* ================================================================== */
static int shell_awaiting;   /* 1 while a kernel reply is still pending */

static const struct { const char *name; int type; const char *usage; } KCMDS[] = {
    { "ps",     MSG_PS_REQ,     "ps [pid]           list processes, or show one PCB in full" },
    { "top",    MSG_TOP_REQ,    "top                one snapshot: processes, CPUs, memory, module" },
    { "time",   MSG_TIME_REQ,   "time               uptime in ticks and seconds" },
    { "mem",    MSG_MEM_REQ,    "mem                memory block usage" },
    { "spawn",  MSG_SPAWN_REQ,  "spawn <name> [n]   create a scripted process needing n CPU ticks" },
    { "kill",   MSG_KILL_REQ,   "kill <pid>         terminate a process" },
    { "trace",  MSG_TRACE_REQ,  "trace [on|off|N]   switch the log, or dump the last N events" },
    { "pause",  MSG_PAUSE_REQ,  "pause              stop scheduling (shell stays responsive)" },
    { "step",   MSG_STEP_REQ,   "step [n]           advance n ticks (default 1), then pause" },
    { "resume", MSG_RESUME_REQ, "resume             return to free-running" },
    { "run",    MSG_RUN_REQ,    "run <module>       start a module as its own task" }
};
#define NKCMDS (sizeof KCMDS / sizeof KCMDS[0])

static void shell_prompt(void)
{
    fputs("ios> ", stdout);
    fputs(sys_peek_line(), stdout);    /* redraw anything half-typed */
}

static void shell_help(void)
{
    char   mods[64];
    size_t i;

    puts("Commands:");
    puts("  help                show this list");
    puts("  clear               clear the screen");
    for (i = 0; i < NKCMDS; i++) printf("  %s\n", KCMDS[i].usage);
    puts("  exit                shut down iOS");
    sys_list_modules(mods, sizeof mods);
    printf("Modules for 'run': %s\n", mods);
    puts("A running module adds its own commands (e.g. 'sched help').");
}

static void shell_execute(int self, char *input)
{
    char   full[CMD_MAX];
    char  *line = trim(input);
    char  *cmd = line, *args = line;
    size_t i;
    int    pid;

    if (*line == '\0') return;
    snprintf(full, sizeof full, "%s", line);      /* keep the whole line */

    while (*args && !isspace((unsigned char)*args)) args++;   /* split cmd/args */
    if (*args) {
        *args++ = '\0';
        while (isspace((unsigned char)*args)) args++;
    }

    if (strcmp(cmd, "help") == 0)  { shell_help(); return; }
    if (strcmp(cmd, "clear") == 0) { system("cls"); return; }
    if (strcmp(cmd, "exit") == 0) {
        puts("Shutting down iOS...");
        sys_send(self, PID_KERNEL, MSG_SHUTDOWN_REQ, "");
        shell_awaiting = 1;                       /* suppress the prompt */
        return;
    }

    for (i = 0; i < NKCMDS; i++)                  /* built-in kernel commands */
        if (strcmp(cmd, KCMDS[i].name) == 0) {
            if (sys_send(self, PID_KERNEL, KCMDS[i].type, args) < 0)
                puts("error: kernel mailbox is full, try again");
            else
                shell_awaiting = 1;               /* the kernel will reply */
            return;
        }

    pid = sys_lookup_command(cmd);                /* a module's command?  */
    if (pid > 0) {
        if (sys_send(self, pid, MSG_MODULE_CMD, full) < 0)
            puts("error: module mailbox is full, try again");
        return;                                   /* its reply arrives later */
    }
    if (pid == 0)
        printf("'%s' belongs to a module that is not running. Use: run <module>\n", cmd);
    else
        printf("Unknown command '%s'. Type 'help'.\n", cmd);
}

static void shell_task(int self)
{
    static int started = 0;
    Message m;
    char    line[CMD_MAX];
    int     activity = 0;

    if (!started) {
        started = 1;
        puts("iOS Mini-OS  -  type 'help' for commands");
        shell_prompt();
    }

    while (sys_recv(self, &m, 0)) {               /* 1. print incoming replies */
        if (!shell_awaiting) putchar('\n');       /*    async: leave typed text */
        fputs(m.payload, stdout);
        if (m.length == 0 || m.payload[m.length - 1] != '\n') putchar('\n');
        shell_awaiting = 0;
        activity = 1;
    }
    if (sys_readline(line, sizeof line)) {        /* 2. run a finished line    */
        shell_execute(self, line);
        activity = 1;
    }
    if (activity && !shell_awaiting) shell_prompt();
    if (shell_awaiting)                           /* waiting for the kernel's reply */
        sys_block(self, WF_MAILBOX);
    else if (!activity)                           /* nothing to do: sleep           */
        sys_block(self, WF_KEYBOARD);
}

/* ================================================================== */
/*  USER-LEVEL TASK 2: SCHEDULER MODULE  --  PLACEHOLDER               */
/*  TODO(Longcob/Japos): replace the body with the real simulator.     */
/*  Keep the pattern: block on the mailbox, answer with IPC messages,  */
/*  log to the trace, report metrics for top.                          */
/* ================================================================== */
static void sched_module_task(int self)
{
    static int handled = 0;
    Message m;
    char    out[MAX_PAYLOAD], metrics[64];

    if (!sys_recv(self, &m, 1)) return;           /* empty: now BLOCKED */
    if (m.type != MSG_MODULE_CMD) return;

    handled++;
    sys_send(self, PID_KERNEL, MSG_TRACE_LOG, m.payload);   /* shared trace */

    snprintf(out, sizeof out,
             "[sched] placeholder received: \"%.200s\"\n"
             "[sched] the real FCFS/SJF/SRT/Priority/RR simulator goes here",
             m.payload);
    sys_send(self, m.sender, MSG_SCHED_RESULT, out);        /* back to shell */

    snprintf(metrics, sizeof metrics, "sched: %d command(s) handled", handled);
    sys_send(self, PID_KERNEL, MSG_TOP_REPLY, metrics);     /* line in top   */
}

/* ================================================================== */
/*  BOOT + MAIN                                                        */
/* ================================================================== */
static void kernel_boot(void)
{
    trace_log("boot: iOS kernel starting");

    /* register every module here (the hook) */
    module_register("sched", sched_module_task, "sched");

    /* only the shell exists at boot; modules start with 'run' */
    shell_pid = kernel_create("shell", shell_task, PF_SYSTEM, 0);
}

int main(void)
{
    unsigned long last_tick_ms = 0;

    setvbuf(stdout, NULL, _IONBF, 0);             /* show output immediately */
    kernel_boot();
    service_system_tasks();                       /* shell prints its banner first */

    while (kernel_alive) {                        /* one pass = one host cycle */
        kbd_poll();
        service_system_tasks();
        kernel_service();

        if (exec_mode == EXEC_RUNNING) {          /* free-running: real-time ticks */
            unsigned long now = now_ms();
            if (now - last_tick_ms >= TICK_MS) {
                last_tick_ms = now;
                kernel_tick();
            }
        } else if (exec_mode == EXEC_STEPPING) {  /* stepping: as fast as possible */
            kernel_tick();
        }                                         /* PAUSED: no time passes  */

        Sleep(HOST_CYCLE_MS);
    }

    printf("iOS halted at tick %lu.\n", system_ticks);
    return 0;
}