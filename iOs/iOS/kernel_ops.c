/* ===================================================================
 *  kernel_ops.c  -  Mailboxes/IPC, trace buffer, top, fixed-block
 *                   memory manager + mem,
 *                   and module registration hook.
 *  Owner: Yee
 * =================================================================== */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "kernel.h"

const char *const mode_str[] = { "RUNNING", "PAUSED", "STEPPING" };

Mailbox mbox[MAX_PROCS];
char    module_metrics[128];

static Module        modules[MAX_MODULES];
static int           module_count  = 0;
static char          trace_buf[TRACE_SIZE][TRACE_LINE];
static unsigned long trace_count   = 0;
static int           trace_enabled = 1;

#define MEM_FREE (-1)
static int           block_owner[MEM_BLOCKS];   /* D3: MEM - owner PID per block */

/* ------------------------------------------------------------------ */
/*  Trace Log                                                          */
/* ------------------------------------------------------------------ */
void trace_log(const char *fmt, ...)
{
    char    text[TRACE_LINE - 12];
    va_list ap;

    if (!trace_enabled) return;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    snprintf(trace_buf[trace_count % TRACE_SIZE], TRACE_LINE,
             "[%lu] %s", timer_get_ticks(), text);
    trace_count++;
}

void cmd_trace(const char *arg, char *out, size_t size)
{
    unsigned long n = 10, avail, first, i;

    if (strcmp(arg, "on") == 0)  { trace_enabled = 1; bprintf(out, size, "trace on");  return; }
    if (strcmp(arg, "off") == 0) { trace_enabled = 0; bprintf(out, size, "trace off"); return; }
    if (strcmp(arg, "dump") == 0) {
        n = TRACE_SIZE;                       /* whole circular buffer     */
    } else {
        if (*arg && atoi(arg) > 0) n = (unsigned long)atoi(arg);
        if (n > 40) n = 40;
    }

    avail = trace_count < TRACE_SIZE ? trace_count : TRACE_SIZE;
    if (n > avail) n = avail;
    first = trace_count - n;

    bprintf(out, size, "trace (%s): last %lu of %lu events\n",
            trace_enabled ? "on" : "off", n, trace_count);
    for (i = first; i < trace_count; i++) {
        bprintf(out, size, "%s\n", trace_buf[i % TRACE_SIZE]);
    }
}

/* ------------------------------------------------------------------ */
/*  Mailboxes + Message Delivery                                       */
/* ------------------------------------------------------------------ */
int mb_push(Mailbox *mb, const Message *m)
{
    if (mb->count >= MAILBOX_SIZE) return -1;
    mb->q[(mb->head + mb->count) % MAILBOX_SIZE] = *m;
    mb->count++;
    return 0;
}

int mb_pop(Mailbox *mb, Message *m)
{
    if (mb->count == 0) return 0;
    *m = mb->q[mb->head];
    mb->head = (mb->head + 1) % MAILBOX_SIZE;
    mb->count--;
    return 1;
}

int ipc_deliver(Message *m)
{
    Pcb *r;

    if (m->receiver < 0 || m->receiver >= MAX_PROCS) return -1;
    if (m->receiver != PID_KERNEL && !proc_pid_alive(m->receiver)) return -1;

    m->tick = timer_get_ticks();
    if (mb_push(&mbox[m->receiver], m) < 0) {
        trace_log("mailbox of pid %d full: dropped msg type %d",
                  m->receiver, m->type);
        return -1;
    }
    if (m->receiver != PID_KERNEL) {
        r = &pcb[m->receiver];
        if (r->state == STATE_BLOCKED &&
            (r->waiting_for == WF_MAILBOX || r->waiting_for == WF_KEYBOARD)) {
            proc_wake(r);
        }
    }
    return 0;
}

int ipc_send_text(int from, int to, int type, const char *text)
{
    Message m;
    memset(&m, 0, sizeof(m));
    m.type     = type;
    m.sender   = from;
    m.receiver = to;
    strncpy(m.payload, text, MAX_PAYLOAD - 1);
    m.length   = (int)strlen(m.payload);
    return ipc_deliver(&m);
}

void ipc_reply(int to, const char *text)
{
    ipc_send_text(PID_KERNEL, to, MSG_REPLY, text);
}

/* ------------------------------------------------------------------ */
/*  top & mem Commands                                                 */
/* ------------------------------------------------------------------ */
static void format_bar(char *dst, size_t size, int pct)
{
    char b[11];
    int  i, fill = pct / 10;

    for (i = 0; i < 10; i++) b[i] = (i < fill) ? '#' : '.';
    b[10] = '\0';
    snprintf(dst, size, "[%s] %3d%%", b, pct);
}

void cmd_top(char *out, size_t size)
{
    int  i, c, pct;
    char b[32];

    bprintf(out, size, "=== iOS top ===  tick %lu (%.1f s)  mode: %s  CPUs: %d\n\n",
            timer_get_ticks(), timer_get_uptime_sec(),
            mode_str[exec_mode], NUM_CPUS);

    bprintf(out, size, "PROCESSES\n  PID  NAME             STATE    TICKS\n");
    for (i = 1; i < MAX_PROCS; i++) {
        if (pcb[i].state != STATE_FREE) {
            bprintf(out, size, "  %3d  %-15s  %-8s %5lu\n",
                    pcb[i].pid, pcb[i].name, state_str[pcb[i].state],
                    pcb[i].cpu_ticks);
        }
    }

    bprintf(out, size, "\nCPUS\n");
    for (c = 0; c < NUM_CPUS; c++) {
        pct = cpus[c].total_ticks
                ? (int)(cpus[c].busy_ticks * 100 / cpus[c].total_ticks) : 0;
        format_bar(b, sizeof(b), pct);
        bprintf(out, size, "  cpu%d %s  last ran: %s\n", c, b,
                cpus[c].current ? cpus[c].current->name : "idle");
    }

    {
        int used = mem_used();
        format_bar(b, sizeof(b), used * 100 / MEM_BLOCKS);
        bprintf(out, size, "\nMEMORY\n  total/used/free blocks: %d/%d/%d  %s\n",
                MEM_BLOCKS, used, MEM_BLOCKS - used, b);
    }
    bprintf(out, size, "\nMODULE\n  %s\n",
            module_metrics[0] ? module_metrics : "(no metrics reported yet)");
}

void cmd_mem(char *out, size_t size)
{
    int  i, used = mem_used();
    char b[32];

    format_bar(b, sizeof(b), used * 100 / MEM_BLOCKS);
    bprintf(out, size, "Memory pool: %d blocks x %d B = %d B\n",
            MEM_BLOCKS, MEM_BLOCK_SIZE, MEM_BLOCKS * MEM_BLOCK_SIZE);
    bprintf(out, size, "Used: %d/%d  %s   Free: %d\n\n",
            used, MEM_BLOCKS, b, MEM_BLOCKS - used);

    /* block-style map: one cell per block, owner PID or '..' if free */
    bprintf(out, size, "Block map (8 per row, '..' = free):\n");
    for (i = 0; i < MEM_BLOCKS; i++) {
        if (i % 8 == 0) bprintf(out, size, "  %02d: ", i);
        if (block_owner[i] == MEM_FREE) bprintf(out, size, "[.. ]");
        else                            bprintf(out, size, "[P%-2d]", block_owner[i]);
        if (i % 8 == 7 || i == MEM_BLOCKS - 1) bprintf(out, size, "\n");
    }

    /* per-process holdings (counted from the pool, not trusted from PCB) */
    bprintf(out, size, "\n  PID  NAME             BLOCKS\n");
    for (i = 1; i < MAX_PROCS; i++) {
        int j, n = 0;
        for (j = 0; j < MEM_BLOCKS; j++) if (block_owner[j] == i) n++;
        if (n > 0) {
            bprintf(out, size, "  %3d  %-15s  %d\n", i, pcb[i].name, n);
        }
    }
    if (used == 0) bprintf(out, size, "  (no blocks allocated)\n");
}

/* ------------------------------------------------------------------ */
/*  Fixed-Block Memory Manager                                         */
/*  The pool is MEM_BLOCKS equal-sized blocks. Each entry of           */
/*  block_owner[] holds the PID that owns that block, or MEM_FREE.     */
/*  Because every block is the same size there is no external          */
/*  fragmentation: any n free blocks satisfy a request for n.          */
/* ------------------------------------------------------------------ */
void mem_init(void)
{
    int i;
    for (i = 0; i < MEM_BLOCKS; i++) block_owner[i] = MEM_FREE;
}

int mem_used(void)
{
    int i, n = 0;
    for (i = 0; i < MEM_BLOCKS; i++) if (block_owner[i] != MEM_FREE) n++;
    return n;
}

int mem_alloc(int pid, int n)
{
    int i, free_n;

    if (n <= 0) return 0;
    free_n = MEM_BLOCKS - mem_used();
    if (free_n < n) {
        trace_log("mem: alloc FAILED pid %d wants %d, free %d", pid, n, free_n);
        return -1;
    }
    for (i = 0; i < MEM_BLOCKS && n > 0; i++) {   /* first fit */
        if (block_owner[i] == MEM_FREE) {
            block_owner[i] = pid;
            n--;
        }
    }
    trace_log("mem: alloc %d block(s) -> pid %d (free %d)",
              free_n - (MEM_BLOCKS - mem_used()), pid, MEM_BLOCKS - mem_used());
    return 0;
}

int mem_free(int pid)
{
    int i, n = 0;

    for (i = 0; i < MEM_BLOCKS; i++) {
        if (block_owner[i] == pid) {
            block_owner[i] = MEM_FREE;
            n++;
        }
    }
    if (n > 0) {
        trace_log("mem: freed %d block(s) from pid %d (free %d)",
                  n, pid, MEM_BLOCKS - mem_used());
    }
    return n;
}

/* ------------------------------------------------------------------ */
/*  Module Registry (Req 8)                                            */
/* ------------------------------------------------------------------ */
int module_register(const char *name, TaskFn entry, const char *command)
{
    if (module_count >= MAX_MODULES) return -1;
    modules[module_count].name    = name;
    modules[module_count].entry   = entry;
    modules[module_count].command = command;
    modules[module_count].pid     = 0;
    module_count++;
    return 0;
}

Module *module_find(const char *name)
{
    int i;
    for (i = 0; i < module_count; i++) {
        if (strcmp(modules[i].name, name) == 0) return &modules[i];
    }
    return NULL;
}

void module_list(char *buf, size_t size)
{
    int i;
    buf[0] = '\0';
    for (i = 0; i < module_count; i++) {
        bprintf(buf, size, "%s%s", i ? ", " : "", modules[i].name);
    }
}

void module_notify_exit(int pid)
{
    int i;
    for (i = 0; i < module_count; i++) {
        if (modules[i].pid == pid) modules[i].pid = 0;
    }
}