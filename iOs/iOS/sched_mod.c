/* ===================================================================
 *  sched_mod.c  -  iOS Uniprocessor Scheduling Module (CpE 3106)
 *  Module sub-team: Longcob / Japos
 *
 *  Tick-based simulation of one CPU:
 *    fcfs  First-Come, First-Served     non-preemptive
 *    sjf   Shortest Job First           non-preemptive
 *    srt   Shortest Remaining Time      preemptive
 *    prio  Priority                     non-preemptive
 *    rr    Round Robin, adjustable Q    preemptive
 *    mlfq  Multilevel Feedback Queue    preemptive (stretch goal)
 *
 *  Conventions: higher priority number = higher priority.
 *  Ties are broken by earlier arrival, then lower PID.
 * =================================================================== */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "kernel.h"

#define MAX_JOBS     16
#define MAX_TICKS    1024
#define MLFQ_LEVELS  3
#define IDLE         (-1)
#define TICK_WIDTH   4           /* characters per tick in the Gantt chart */
#define OUT_SIZE     MAX_PAYLOAD /* matches IPC payload capacity (16384)   */

typedef enum { ALG_FCFS, ALG_SJF, ALG_SRT, ALG_PRIO, ALG_RR, ALG_MLFQ, ALG_COUNT } Algorithm;

static const char *alg_key[ALG_COUNT]  = { "fcfs", "sjf", "srt", "prio", "rr", "mlfq" };
static const char *alg_name[ALG_COUNT] = { "FCFS", "SJF", "SRT", "Priority", "RR", "MLFQ" };

/* One row of the workload as the user enters it. */
typedef struct {
    int pid;
    int arrival;
    int burst;
    int priority;
} Process;

typedef struct {
    Process procs[MAX_JOBS];
    int count;
    int quantum;               /* RR quantum; MLFQ level 0 quantum */
} Workload;

/* Output of one simulation run. Arrays are indexed like wl.procs. */
typedef struct {
    int gantt[MAX_TICKS];      /* PID that ran at each tick, or IDLE */
    int ticks;                 /* length of the Gantt chart */
    int finish[MAX_JOBS];
    int waiting[MAX_JOBS];
    int turnaround[MAX_JOBS];
    double avg_wait;
    double avg_turnaround;
} Result;

/* Per-job state used during one simulation. */
typedef struct {
    Process p;
    int remaining;             /* CPU ticks still needed */
    int enq;                   /* queue stamp: smaller = waiting longer */
    int level;                 /* MLFQ level, 0 is the highest */
    int slice;                 /* ticks used in the current quantum */
    int ready;                 /* has arrived */
    int finish;                /* completion tick, or -1 */
} Job;

typedef struct {
    char text[OUT_SIZE];
    int len;
} Out;

static Workload wl = { .count = 0, .quantum = 2 };
static int      sim_runs = 0;
static char     last_alg_str[32] = "none";

/* ------------------------------------------------------------------ */
/* Output buffer                                                       */
/* ------------------------------------------------------------------ */

static void out_print(Out *o, const char *fmt, ...)
{
    va_list ap;
    int room = OUT_SIZE - o->len - 1;
    int n;

    if (room <= 0)
        return;
    va_start(ap, fmt);
    n = vsnprintf(o->text + o->len, (size_t)room, fmt, ap);
    va_end(ap);
    if (n > 0)
        o->len += (n < room) ? n : room - 1;
}

/* ------------------------------------------------------------------ */
/* Workload                                                            */
/* ------------------------------------------------------------------ */

static int proc_cmp(const void *a, const void *b)
{
    const Process *x = a, *y = b;
    if (x->arrival != y->arrival)
        return x->arrival - y->arrival;
    return x->pid - y->pid;
}

/* Keeps the workload in (arrival, PID) order so arrivals at the same tick
 * enter the ready queue in a fixed order. */
static void sort_workload(void)
{
    qsort(wl.procs, (size_t)wl.count, sizeof(Process), proc_cmp);
}

static int level_quantum(int level)
{
    return wl.quantum << level;     /* quantum doubles at each lower level */
}

/* ------------------------------------------------------------------ */
/* Selection rules                                                     */
/* ------------------------------------------------------------------ */

/* Returns 1 if job a should get the CPU before job b under alg. */
static int better(const Job *a, const Job *b, Algorithm alg)
{
    switch (alg) {
    case ALG_SJF:
        if (a->p.burst != b->p.burst)
            return a->p.burst < b->p.burst;
        break;
    case ALG_SRT:
        if (a->remaining != b->remaining)
            return a->remaining < b->remaining;
        break;
    case ALG_PRIO:
        if (a->p.priority != b->p.priority)
            return a->p.priority > b->p.priority;
        break;
    case ALG_MLFQ:
        if (a->level != b->level)
            return a->level < b->level;
        break;
    default:                   /* FCFS and RR: queue order only */
        break;
    }
    return a->enq < b->enq;
}

/* Index of the best ready, unfinished job other than cur, or -1. */
static int select_job(const Job *j, int n, int cur, Algorithm alg)
{
    int best = -1;
    for (int i = 0; i < n; i++) {
        if (i == cur || !j[i].ready || j[i].finish >= 0)
            continue;
        if (best < 0 || better(&j[i], &j[best], alg))
            best = i;
    }
    return best;
}

/* ------------------------------------------------------------------ */
/* Simulation                                                          */
/* ------------------------------------------------------------------ */

static void simulate(Algorithm alg, Result *r)
{
    Job j[MAX_JOBS];
    int n = wl.count;
    int seq = 0;               /* queue stamp counter */
    int cur = -1;              /* index of the running job, or -1 */
    int done = 0;

    memset(r, 0, sizeof *r);
    for (int i = 0; i < n; i++) {
        j[i].p = wl.procs[i];
        j[i].remaining = wl.procs[i].burst;
        j[i].enq = 0;
        j[i].level = 0;
        j[i].slice = 0;
        j[i].ready = 0;
        j[i].finish = -1;
    }

    for (int t = 0; done < n && t < MAX_TICKS; t++) {

        /* 1. Admit jobs arriving at this tick, in (arrival, PID) order. */
        for (int i = 0; i < n; i++) {
            if (!j[i].ready && j[i].p.arrival == t) {
                j[i].ready = 1;
                j[i].enq = ++seq;
            }
        }

        /* 2. Decide whether the running job must give up the CPU. */
        if (cur >= 0) {
            int yield = 0;

            if (alg == ALG_RR && j[cur].slice >= wl.quantum)
                yield = 1;

            if (alg == ALG_MLFQ && j[cur].slice >= level_quantum(j[cur].level)) {
                yield = 1;     /* used its full quantum: demote one level */
                if (j[cur].level < MLFQ_LEVELS - 1)
                    j[cur].level++;
            }

            if (alg == ALG_SRT || alg == ALG_MLFQ) {
                int b = select_job(j, n, cur, alg);
                if (b >= 0) {
                    if (alg == ALG_SRT && j[b].remaining < j[cur].remaining)
                        yield = 1;
                    if (alg == ALG_MLFQ && j[b].level < j[cur].level)
                        yield = 1;
                }
            }

            if (yield) {
                j[cur].enq = ++seq;   /* goes to the back of its queue */
                j[cur].slice = 0;
                cur = -1;
            }
        }

        /* 3. If the CPU is idle, dispatch the best ready job. */
        if (cur < 0) {
            int b = select_job(j, n, -1, alg);
            if (b >= 0) {
                cur = b;
                j[b].slice = 0;
            }
        }

        /* 4. Run one tick. */
        if (cur >= 0) {
            r->gantt[t] = j[cur].p.pid;
            j[cur].remaining--;
            j[cur].slice++;
            if (j[cur].remaining == 0) {
                j[cur].finish = t + 1;
                done++;
                cur = -1;
            }
        } else {
            r->gantt[t] = IDLE;
        }
        r->ticks = t + 1;
    }

    /* 5. Metrics: turnaround = finish - arrival, waiting = turnaround - burst. */
    {
        double wsum = 0.0, tsum = 0.0;
        for (int i = 0; i < n; i++) {
            r->finish[i] = j[i].finish;
            r->turnaround[i] = j[i].finish - j[i].p.arrival;
            r->waiting[i] = r->turnaround[i] - j[i].p.burst;
            wsum += r->waiting[i];
            tsum += r->turnaround[i];
        }
        if (n > 0) {
            r->avg_wait = wsum / n;
            r->avg_turnaround = tsum / n;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Output formatting                                                   */
/* ------------------------------------------------------------------ */

static void axis_put(char *axis, int col, int value)
{
    char tmp[12];
    int len = sprintf(tmp, "%d", value);
    memcpy(axis + col, tmp, (size_t)len);
}

/* Block-style Gantt chart. Consecutive ticks of one process form one block;
 * tick numbers sit under the block boundaries. */
static void print_gantt(Out *o, const Result *r)
{
    static char bar[MAX_TICKS * TICK_WIDTH + 2];
    static char axis[MAX_TICKS * TICK_WIDTH + 8];
    int bl = 0;
    int t = 0;

    int alen = TICK_WIDTH * r->ticks + 4;   /* only as long as the chart */
    memset(axis, ' ', (size_t)alen);
    axis[alen] = '\0';

    bar[bl++] = '|';
    while (t < r->ticks) {
        int v = r->gantt[t];
        int s = t;
        int w, L, pad;
        char lab[8];

        while (t < r->ticks && r->gantt[t] == v)
            t++;

        w = TICK_WIDTH * (t - s) - 1;
        if (v == IDLE)
            strcpy(lab, "--");
        else
            sprintf(lab, "P%d", v);
        L = (int)strlen(lab);
        pad = (w - L) / 2;

        for (int k = 0; k < w; k++)
            bar[bl++] = (k >= pad && k < pad + L) ? lab[k - pad] : ' ';
        bar[bl++] = '|';

        axis_put(axis, TICK_WIDTH * s, s);
    }
    axis_put(axis, TICK_WIDTH * r->ticks, r->ticks);
    bar[bl] = '\0';

    out_print(o, "%s\n%s\n", bar, axis);
}

static void print_table(Out *o, const Result *r)
{
    out_print(o, "PID   Arrival  Burst  Priority  Finish  Waiting  Turnaround\n");
    for (int i = 0; i < wl.count; i++) {
        const Process *p = &wl.procs[i];
        out_print(o, "P%-4d %-8d %-6d %-9d %-7d %-8d %d\n",
                  p->pid, p->arrival, p->burst, p->priority,
                  r->finish[i], r->waiting[i], r->turnaround[i]);
    }
    out_print(o, "Average waiting time: %.2f    Average turnaround time: %.2f\n",
              r->avg_wait, r->avg_turnaround);
}

static void print_run(Out *o, Algorithm alg)
{
    static Result r;
    simulate(alg, &r);
    out_print(o, "\n%s  (quantum = %d)\n", alg_name[alg], wl.quantum);
    print_gantt(o, &r);
    out_print(o, "\n");
    print_table(o, &r);
}

/* ------------------------------------------------------------------ */
/* Shell commands                                                      */
/* ------------------------------------------------------------------ */

static void cmd_help(Out *o)
{
    out_print(o,
        "Scheduling module commands:\n"
        "  sched add <pid> <arrival> <burst> <priority>   add a process\n"
        "                                                 (higher priority number = higher priority)\n"
        "  sched list                                     show the workload\n"
        "  sched load                                     load the demo workload\n"
        "  sched clear                                    remove all processes\n"
        "  sched quantum <n>                              set the RR quantum (MLFQ level 0)\n"
        "  sched run <fcfs|sjf|srt|prio|rr|mlfq>         run one algorithm\n"
        "  sched compare                                  run every algorithm on the same workload\n");
}

static void cmd_list(Out *o)
{
    if (wl.count == 0) {
        out_print(o, "Workload is empty. Use 'sched load' or 'sched add'.\n");
        return;
    }
    out_print(o, "PID   Arrival  Burst  Priority\n");
    for (int i = 0; i < wl.count; i++)
        out_print(o, "P%-4d %-8d %-6d %d\n", wl.procs[i].pid, wl.procs[i].arrival,
                  wl.procs[i].burst, wl.procs[i].priority);
}

static int add_process(int pid, int arrival, int burst, int priority, Out *o)
{
    if (wl.count >= MAX_JOBS) {
        out_print(o, "Error: the workload holds at most %d processes.\n", MAX_JOBS);
        return 0;
    }
    if (pid < 1 || pid > 99) {
        out_print(o, "Error: PID must be between 1 and 99.\n");
        return 0;
    }
    if (arrival < 0 || arrival > 100) {
        out_print(o, "Error: arrival time must be between 0 and 100.\n");
        return 0;
    }
    if (burst < 1 || burst > 50) {
        out_print(o, "Error: burst time must be between 1 and 50.\n");
        return 0;
    }
    if (priority < 0 || priority > 99) {
        out_print(o, "Error: priority must be between 0 and 99.\n");
        return 0;
    }
    for (int i = 0; i < wl.count; i++) {
        if (wl.procs[i].pid == pid) {
            out_print(o, "Error: P%d already exists.\n", pid);
            return 0;
        }
    }
    wl.procs[wl.count].pid = pid;
    wl.procs[wl.count].arrival = arrival;
    wl.procs[wl.count].burst = burst;
    wl.procs[wl.count].priority = priority;
    wl.count++;
    sort_workload();
    out_print(o, "Added P%d.\n", pid);
    return 1;
}

static void cmd_load(Out *o)
{
    /* Demo workload: the four-process example used in class. */
    wl.count = 0;
    add_process(1, 0, 5, 2, o);
    add_process(2, 2, 3, 4, o);
    add_process(3, 3, 1, 5, o);
    add_process(4, 4, 8, 1, o);
    out_print(o, "Demo workload loaded (%d processes).\n", wl.count);
}

static int parse_algorithm(const char *s, Algorithm *alg)
{
    for (int a = 0; a < ALG_COUNT; a++) {
        if (strcmp(s, alg_key[a]) == 0) {
            *alg = (Algorithm)a;
            return 1;
        }
    }
    return 0;
}

static void cmd_compare(Out *o)
{
    static Result r;
    out_print(o, "Comparison on the same workload (quantum = %d)\n", wl.quantum);
    out_print(o, "\n%-10s %-10s %-14s %s\n", "Algorithm", "Avg wait", "Avg turnaround", "Total ticks");
    for (int a = 0; a < ALG_COUNT; a++) {
        simulate((Algorithm)a, &r);
        out_print(o, "%-10s %-10.2f %-14.2f %d\n", alg_name[a], r.avg_wait,
                  r.avg_turnaround, r.ticks);
    }
    out_print(o, "\n");
    for (int a = 0; a < ALG_COUNT; a++)
        print_run(o, (Algorithm)a);
}

/* Handles one command line. Returns 0 if the line is not a sched command. */
static int sched_command(const char *line, Out *o)
{
    const char *p = line;
    char cmd[16] = "";
    int a1, a2, a3, a4, q;
    Algorithm alg;

    while (*p == ' ' || *p == '\t')
        p++;
    if (strncmp(p, "sched", 5) != 0)
        return 0;
    p += 5;

    if (sscanf(p, "%15s", cmd) != 1 || strcmp(cmd, "help") == 0) {
        cmd_help(o);
    } else if (strcmp(cmd, "add") == 0) {
        if (sscanf(p, "%*s %d %d %d %d", &a1, &a2, &a3, &a4) != 4)
            out_print(o, "Usage: sched add <pid> <arrival> <burst> <priority>\n");
        else
            add_process(a1, a2, a3, a4, o);
    } else if (strcmp(cmd, "list") == 0) {
        cmd_list(o);
    } else if (strcmp(cmd, "load") == 0) {
        cmd_load(o);
    } else if (strcmp(cmd, "clear") == 0) {
        wl.count = 0;
        out_print(o, "Workload cleared.\n");
    } else if (strcmp(cmd, "quantum") == 0) {
        if (sscanf(p, "%*s %d", &q) != 1 || q < 1 || q > 20)
            out_print(o, "Usage: sched quantum <1-20>\n");
        else {
            wl.quantum = q;
            out_print(o, "Quantum set to %d.\n", q);
        }
    } else if (strcmp(cmd, "run") == 0) {
        char name[16] = "";
        if (wl.count == 0)
            out_print(o, "Workload is empty. Use 'sched load' first.\n");
        else if (sscanf(p, "%*s %15s", name) != 1 || !parse_algorithm(name, &alg))
            out_print(o, "Usage: sched run <fcfs|sjf|srt|prio|rr|mlfq>\n");
        else {
            print_run(o, alg);
            sim_runs++;
            snprintf(last_alg_str, sizeof(last_alg_str), "%s", alg_name[alg]);
        }
    } else if (strcmp(cmd, "compare") == 0) {
        if (wl.count == 0)
            out_print(o, "Workload is empty. Use 'sched load' first.\n");
        else {
            cmd_compare(o);
            sim_runs++;
            snprintf(last_alg_str, sizeof(last_alg_str), "COMPARE");
        }
    } else {
        out_print(o, "Unknown sched command '%s'. Try 'sched help'.\n", cmd);
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Kernel IPC Module Task Entry Point                                  */
/* ------------------------------------------------------------------ */

void sched_mod_task(int self)
{
    static Out o;
    Message    m;
    char       metrics[128];

    /* Block on mailbox until shell forwards a 'sched ...' command */
    if (!sys_recv(self, &m, 1))
        return;
    if (m.type != MSG_MODULE_CMD)
        return;

    o.len     = 0;
    o.text[0] = '\0';
    sched_command(m.payload, &o);

    /* 1. Log event to shared kernel trace buffer */
    sys_send(self, PID_KERNEL, MSG_TRACE_LOG, m.payload);

    /* 2. Reply to shell with Gantt chart / metrics table */
    sys_send(self, m.sender, MSG_SCHED_RESULT, o.text);

    /* 3. Update this module's line in 'top' */
    snprintf(metrics, sizeof(metrics),
             "sched: %d job(s), Q=%d, runs=%d (last: %s)",
             wl.count, wl.quantum, sim_runs, last_alg_str);
    sys_send(self, PID_KERNEL, MSG_TOP_REPLY, metrics);
}