/* ===================================================================
 *  proc.c  -  Process table, PCB lifecycle, scripted tasks,
 *             create/terminate, spawn, kill, and ps commands.
 *  Owner: Parañaque
 * =================================================================== */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"

const char *const state_str[] = {
    "FREE", "NEW", "READY", "RUNNING", "BLOCKED", "EXIT"
};

const char *const wait_str[] = {
    "-", "MAILBOX", "KEYBOARD", "IO_EVENT"
};

Pcb pcb[MAX_PROCS];

/* Built-in scripted workload presets so `spawn <name>` works out of the box */
typedef struct {
    const char *name;
    int         mem_blocks;
    int         step_count;
    TaskStep    steps[MAX_STEPS];
    const char *desc;
} WorkloadPreset;

static const WorkloadPreset PRESETS[] = {
    {
        "cpu_job", 1, 1,
        { { STEP_CPU, 5 } },
        "5 CPU ticks"
    },
    {
        "io_job", 2, 3,
        { { STEP_CPU, 2 }, { STEP_IO_WAIT, 3 }, { STEP_CPU, 2 } },
        "2 CPU ticks -> 3 IO wait ticks -> 2 CPU ticks"
    },
    {
        "batch", 3, 1,
        { { STEP_CPU, 8 } },
        "8 CPU ticks (heavy)"
    },
    {
        "quick", 1, 1,
        { { STEP_CPU, 2 } },
        "2 CPU ticks (short)"
    }
};
#define NPRESETS (sizeof(PRESETS) / sizeof(PRESETS[0]))

/* ------------------------------------------------------------------ */
/*  Process Table Helpers                                              */
/* ------------------------------------------------------------------ */
void proc_table_init(void)
{
    memset(pcb, 0, sizeof(pcb));
}

int proc_pid_alive(int pid)
{
    return pid > 0 && pid < MAX_PROCS &&
           pcb[pid].state != STATE_FREE &&
           pcb[pid].state != STATE_EXIT;
}

/* Central state-transition helper so every transition is logged with context */
void proc_set_state(Pcb *p, ProcState next_state)
{
    if (!p) return;

    if (!(p->flags & PF_SYSTEM) && p->state != next_state) {
        if (next_state == STATE_BLOCKED) {
            trace_log("pid %d (%s): %s -> BLOCKED (waiting for %s)",
                      p->pid, p->name, state_str[p->state],
                      wait_str[p->waiting_for]);
        } else {
            trace_log("pid %d (%s): %s -> %s",
                      p->pid, p->name, state_str[p->state],
                      state_str[next_state]);
        }
    }
    p->state = next_state;
}

void proc_wake(Pcb *p)
{
    if (!p || p->state != STATE_BLOCKED) return;
    p->waiting_for = WF_NONE;
    proc_set_state(p, STATE_READY);
}

/* Allocate a free PCB slot (prefers untouched FREE slots before reusing EXIT) */
static int alloc_pcb_slot(void)
{
    int pid;

    for (pid = 1; pid < MAX_PROCS; pid++) {
        if (pcb[pid].state == STATE_FREE) return pid;
    }
    for (pid = 1; pid < MAX_PROCS; pid++) {
        if (pcb[pid].state == STATE_EXIT) return pid;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/*  Create & Terminate                                                 */
/* ------------------------------------------------------------------ */
int proc_create(const char *name, TaskFn entry, int flags, int burst, int mem_blocks)
{
    int pid = alloc_pcb_slot();
    if (pid < 0) return PROC_ERR_FULL;

    /* Memory hook (Yee): reclaim anything a reused EXIT slot still holds,
     * then take this process's blocks from the fixed-block pool. */
    mem_free(pid);
    if (mem_alloc(pid, mem_blocks) < 0) return PROC_ERR_NOMEM;

    memset(&pcb[pid], 0, sizeof(Pcb));
    memset(&mbox[pid], 0, sizeof(Mailbox));

    pcb[pid].pid        = pid;
    pcb[pid].entry      = entry;
    pcb[pid].flags      = flags;
    pcb[pid].mem_blocks = mem_blocks;
    pcb[pid].waiting_for = WF_NONE;
    strncpy(pcb[pid].name, name, NAME_LEN - 1);

    /* Configure default single-step CPU burst if this is a scripted process */
    if (entry == NULL) {
        if (burst < 1) burst = 5;
        pcb[pid].burst_left      = burst;
        pcb[pid].step_count      = 1;
        pcb[pid].cur_step        = 0;
        pcb[pid].steps[0].kind   = STEP_CPU;
        pcb[pid].steps[0].ticks  = burst;
        pcb[pid].step_ticks_left = burst;
    }

    /* System tasks start READY immediately; user tasks enter NEW until next tick */
    pcb[pid].state = (flags & PF_SYSTEM) ? STATE_READY : STATE_NEW;
    trace_log("create pid %d (%s) [%s]", pid, pcb[pid].name,
              state_str[pcb[pid].state]);
    return pid;
}

void proc_terminate(int pid)
{
    int c;

    if (pid <= 0 || pid >= MAX_PROCS || pcb[pid].state == STATE_FREE) return;

    /* Detach from any virtual CPU currently holding this PCB */
    for (c = 0; c < NUM_CPUS; c++) {
        if (cpus[c].current == &pcb[pid]) {
            cpus[c].current = NULL;
        }
    }

    proc_set_state(&pcb[pid], STATE_EXIT);
    pcb[pid].waiting_for  = WF_NONE;
    pcb[pid].burst_left   = 0;
    pcb[pid].io_wait_left = 0;
    memset(&mbox[pid], 0, sizeof(Mailbox));
    mem_free(pid);                 /* Memory hook (Yee): return blocks */
    pcb[pid].mem_blocks = 0;
    module_notify_exit(pid);
}

/* ------------------------------------------------------------------ */
/*  Scripted Task Execution                                            */
/* ------------------------------------------------------------------ */
static const WorkloadPreset *find_preset(const char *name)
{
    size_t i;
    for (i = 0; i < NPRESETS; i++) {
        if (strcmp(PRESETS[i].name, name) == 0) return &PRESETS[i];
    }
    return NULL;
}

static int compute_total_cpu_ticks(const TaskStep *steps, int count)
{
    int i, total = 0;
    for (i = 0; i < count; i++) {
        if (steps[i].kind == STEP_CPU) total += steps[i].ticks;
    }
    return total;
}

/* Advance a scripted process by one CPU tick */
void proc_step_scripted(Pcb *p)
{
    TaskStep *cur;

    if (!p || p->entry != NULL) return;

    if (p->cur_step >= p->step_count) {
        trace_log("pid %d (%s) finished all steps", p->pid, p->name);
        proc_terminate(p->pid);
        return;
    }

    cur = &p->steps[p->cur_step];
    if (cur->kind == STEP_CPU) {
        if (p->step_ticks_left > 0) p->step_ticks_left--;
        if (p->burst_left > 0)      p->burst_left--;
    }

    /* Current step completed: advance to next step or terminate */
    if (p->step_ticks_left <= 0) {
        p->cur_step++;
        if (p->cur_step >= p->step_count) {
            trace_log("pid %d (%s) finished its burst", p->pid, p->name);
            proc_terminate(p->pid);
            return;
        }

        cur = &p->steps[p->cur_step];
        p->step_ticks_left = cur->ticks;

        if (cur->kind == STEP_IO_WAIT) {
            p->io_wait_left = cur->ticks;
            p->waiting_for  = WF_IO;
            proc_set_state(p, STATE_BLOCKED);
        }
    }
}

/* Called each timer tick to count down simulated I/O waits on BLOCKED tasks */
void proc_tick_io_waits(void)
{
    int i;
    for (i = 1; i < MAX_PROCS; i++) {
        Pcb *p = &pcb[i];
        if (p->state == STATE_BLOCKED && p->waiting_for == WF_IO) {
            if (--p->io_wait_left <= 0) {
                p->io_wait_left = 0;
                p->cur_step++;
                if (p->cur_step < p->step_count) {
                    p->step_ticks_left = p->steps[p->cur_step].ticks;
                    proc_wake(p);
                } else {
                    proc_terminate(p->pid);
                }
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/*  Shell Commands: spawn, kill, ps                                    */
/* ------------------------------------------------------------------ */
void cmd_spawn(const char *arg, char *out, size_t size)
{
    char   name[NAME_LEN];
    int    burst = 0;
    int    parsed;
    size_t i;

    if (!arg || !*arg) {
        bprintf(out, size,
                "usage: spawn <name> [burst_ticks]  |  spawn list\n"
                "presets: cpu_job, io_job, batch, quick");
        return;
    }

    parsed = sscanf(arg, "%15s %d", name, &burst);
    if (parsed < 1) {
        bprintf(out, size, "usage: spawn <name> [burst_ticks]");
        return;
    }

    if (strcmp(name, "list") == 0) {
        bprintf(out, size, "Available scripted workloads:\n");
        for (i = 0; i < NPRESETS; i++) {
            bprintf(out, size, "  %-10s (%d block) : %s\n",
                    PRESETS[i].name, PRESETS[i].mem_blocks, PRESETS[i].desc);
        }
        return;
    }

    /* Check if name matches a built-in multi-step workload preset */
    if (parsed == 1) {
        const WorkloadPreset *wp = find_preset(name);
        if (wp) {
            int total_cpu = compute_total_cpu_ticks(wp->steps, wp->step_count);
            int pid = proc_create(wp->name, NULL, 0, total_cpu, wp->mem_blocks);
            if (pid == PROC_ERR_NOMEM) {
                bprintf(out, size, "spawn: out of memory (%s needs %d block(s), %d free)",
                        wp->name, wp->mem_blocks, MEM_BLOCKS - mem_used());
                return;
            }
            if (pid < 0) {
                bprintf(out, size, "spawn: process table full (MAX_PROCS=%d)", MAX_PROCS);
                return;
            }
            memcpy(pcb[pid].steps, wp->steps, sizeof(wp->steps));
            pcb[pid].step_count      = wp->step_count;
            pcb[pid].cur_step        = 0;
            pcb[pid].step_ticks_left = wp->steps[0].ticks;
            pcb[pid].burst_left      = total_cpu;

            bprintf(out, size,
                    "spawned pid %d (%s) [%s, %d block(s)] (NEW until next tick)",
                    pid, wp->name, wp->desc, wp->mem_blocks);
            return;
        }
        burst = 5; /* default CPU burst for ad-hoc task names */
    }

    if (burst < 1) burst = 5;
    {
        int pid = proc_create(name, NULL, 0, burst, 1);
        if (pid == PROC_ERR_NOMEM) {
            bprintf(out, size, "spawn: out of memory (needs 1 block, 0 free)");
        } else if (pid < 0) {
            bprintf(out, size, "spawn: process table full (MAX_PROCS=%d)", MAX_PROCS);
        } else {
            bprintf(out, size,
                    "spawned pid %d (%s), needs %d CPU ticks (NEW until next tick)",
                    pid, name, burst);
        }
    }
}

void cmd_kill(const char *arg, char *out, size_t size)
{
    int pid;

    if (!arg || !*arg) {
        bprintf(out, size, "usage: kill <pid>");
        return;
    }

    pid = atoi(arg);
    if (!proc_pid_alive(pid)) {
        bprintf(out, size, "kill: no live process with pid '%s'", arg);
    } else if (pcb[pid].flags & PF_SYSTEM) {
        bprintf(out, size, "kill: pid %d (%s) is a system task and cannot be killed",
                pid, pcb[pid].name);
    } else {
        char saved_name[NAME_LEN];
        strncpy(saved_name, pcb[pid].name, NAME_LEN - 1);
        saved_name[NAME_LEN - 1] = '\0';
        proc_terminate(pid);
        bprintf(out, size, "killed pid %d (%s)", pid, saved_name);
    }
}

void cmd_ps(const char *arg, char *out, size_t size)
{
    int i;

    if (arg && *arg) {
        int pid = atoi(arg);
        const Pcb *p;

        if (pid < 1 || pid >= MAX_PROCS || pcb[pid].state == STATE_FREE) {
            bprintf(out, size, "ps: no process with pid '%s'", arg);
            return;
        }
        p = &pcb[pid];
        bprintf(out, size,
                "PID         : %d\n"
                "Name        : %s\n"
                "State       : %s\n"
                "Waiting for : %s\n"
                "CPU ticks   : %lu\n",
                p->pid, p->name, state_str[p->state],
                wait_str[p->waiting_for], p->cpu_ticks);

        if (p->entry) {
            bprintf(out, size, "Entry point : %p (native task)\n", (void *)p->entry);
        } else {
            bprintf(out, size,
                    "Entry point : (scripted, step %d/%d, %d CPU ticks left)\n",
                    p->cur_step + 1 > p->step_count ? p->step_count : p->cur_step + 1,
                    p->step_count, p->burst_left);
        }
        bprintf(out, size,
                "Mailbox len : %d/%d\n"
                "Memory held : %d block(s)",
                mbox[pid].count, MAILBOX_SIZE, p->mem_blocks);
        return;
    }

    bprintf(out, size, "PID  NAME             STATE    WAITING    TICKS  MEM\n");
    for (i = 1; i < MAX_PROCS; i++) {
        if (pcb[i].state != STATE_FREE) {
            bprintf(out, size, "%3d  %-15s  %-8s %-9s  %5lu  %3d\n",
                    pcb[i].pid, pcb[i].name, state_str[pcb[i].state],
                    wait_str[pcb[i].waiting_for], pcb[i].cpu_ticks,
                    pcb[i].mem_blocks);
        }
    }
}