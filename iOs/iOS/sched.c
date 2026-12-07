/* ===================================================================
 *  sched.c  -  Timer tick counter, time command, and core Round Robin
 *              dispatcher across virtual CPUs.
 *  Owner: Parañaque
 * =================================================================== */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <string.h>
#include <stdio.h>
#include "kernel.h"

Cpu      cpus[NUM_CPUS];
ExecMode exec_mode  = EXEC_RUNNING;
int      steps_left = 0;

static unsigned long system_ticks = 0;
static int           rr_last      = 0; /* last PID selected by Round Robin */

/* ------------------------------------------------------------------ */
/*  Timer Counter & `time` Command                                     */
/* ------------------------------------------------------------------ */
void timer_init(void)
{
    system_ticks = 0;
}

unsigned long timer_get_ticks(void)
{
    return system_ticks;
}

double timer_get_uptime_sec(void)
{
    return (double)system_ticks / (double)TICK_RATE_HZ;
}

void cmd_time(char *out, size_t size)
{
    bprintf(out, size,
            "uptime: %lu ticks = %.1f s   (TICK_RATE_HZ = %d, mode = %s)",
            system_ticks, timer_get_uptime_sec(),
            TICK_RATE_HZ, mode_str[exec_mode]);
}

/* ------------------------------------------------------------------ */
/*  Core Round Robin Scheduler                                         */
/* ------------------------------------------------------------------ */
void sched_init(void)
{
    memset(cpus, 0, sizeof(cpus));
    rr_last    = 0;
    exec_mode  = EXEC_RUNNING;
    steps_left = 0;
}

/* Pick next READY user process after rr_last in circular order.
 * Skips PID 0 (kernel), system tasks (shell), and tasks already RUNNING
 * on another virtual CPU during the same tick. */
static Pcb *rr_pick_next(void)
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

/* Advance simulated OS time by exactly one timer tick */
void sched_tick(void)
{
    int i, c;

    system_ticks++;

    /* 1. Admit NEW user processes into READY queue */
    for (i = 1; i < MAX_PROCS; i++) {
        if (pcb[i].state == STATE_NEW) {
            proc_set_state(&pcb[i], STATE_READY);
        }
    }

    /* 2. Progress simulated I/O waits for BLOCKED scripted tasks */
    proc_tick_io_waits();

    /* 3. Preempt processes whose RR_QUANTUM expired on the prior tick */
    for (c = 0; c < NUM_CPUS; c++) {
        Pcb *prev = cpus[c].current;
        if (prev && prev->state == STATE_RUNNING) {
            if (prev->quantum_used >= RR_QUANTUM) {
                prev->quantum_used = 0;
                prev->state        = STATE_READY;
                cpus[c].current    = NULL;
            }
        } else {
            cpus[c].current = NULL;
        }
    }

    /* 4. Dispatch next READY user task to each available virtual CPU */
    for (c = 0; c < NUM_CPUS; c++) {
        Pcb *p = cpus[c].current;

        cpus[c].total_ticks++;

        if (!p) {
            p = rr_pick_next();
            if (!p) continue; /* CPU remains idle this tick */
            p->quantum_used = 0;
        }

        p->state = STATE_RUNNING;
        p->cpu_ticks++;
        p->quantum_used++;
        cpus[c].busy_ticks++;
        cpus[c].current = p;

        trace_log("cpu%d runs pid %d (%s)", c, p->pid, p->name);

        if (p->entry) {
            p->entry(p->pid);      /* native/module task: execute one step */
        } else {
            proc_step_scripted(p); /* scripted process: execute one tick   */
        }
    }

    /* 5. Handle single-step / N-step debugging countdown */
    if (exec_mode == EXEC_STEPPING && --steps_left <= 0) {
        char note[64];
        steps_left = 0;
        exec_mode  = EXEC_PAUSED;
        trace_log("kernel: step complete -> PAUSED");
        snprintf(note, sizeof(note), "[kernel] paused at tick %lu", system_ticks);
        ipc_send_text(PID_KERNEL, shell_pid, MSG_REPLY, note);
    }
}

/* System tasks (e.g. shell) run on every host cycle when READY, even if PAUSED */
void sched_service_system_tasks(void)
{
    int i;

    for (i = 1; i < MAX_PROCS; i++) {
        Pcb *p = &pcb[i];
        if ((p->flags & PF_SYSTEM) && p->state == STATE_READY) {
            p->state = STATE_RUNNING;
            p->entry(p->pid);
            if (p->state == STATE_RUNNING) {
                p->state = STATE_READY;
            }
        }
    }
}