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
 *
 *  Longcob: scheduling algorithms and simulation loop.
 *  Japos:   workload loader (presets, files, add/remove), metrics
 *           (response time, CPU utilization, throughput), wrapped Gantt
 *           chart, trace events sent through IPC, and the 'top' line.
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
#define GANTT_ROW    18          /* ticks per Gantt row (18 * 4 = 72 cols) */
#define OUT_SIZE     MAX_PAYLOAD /* matches IPC payload capacity (16384)   */
#define OUT_RESERVE  200         /* kept free for the truncation notice    */

#define TQ_MAX       48          /* trace events waiting to be sent        */
#define TQ_TEXT      72          /* fits in one kernel trace line          */
#define TQ_PER_STEP  3           /* trace messages sent per module step    */
#define RUN_EVENTS   30          /* max dispatch/preempt/finish events per run */
#define PATH_LEN     64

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
    int start[MAX_JOBS];       /* first tick the job ran (Japos) */
    int finish[MAX_JOBS];
    int response[MAX_JOBS];    /* start - arrival (Japos) */
    int waiting[MAX_JOBS];
    int turnaround[MAX_JOBS];
    int busy;                  /* ticks the CPU was not idle (Japos) */
    double avg_wait;
    double avg_turnaround;
    double avg_response;       /* (Japos) */
    double utilization;        /* busy / ticks * 100 (Japos) */
    double throughput;         /* processes per tick (Japos) */
} Result;

/* Per-job state used during one simulation. */
typedef struct {
    Process p;
    int remaining;             /* CPU ticks still needed */
    int enq;                   /* queue stamp: smaller = waiting longer */
    int level;                 /* MLFQ level, 0 is the highest */
    int slice;                 /* ticks used in the current quantum */
    int ready;                 /* has arrived */
    int start;                 /* first tick on the CPU, or -1 */
    int finish;                /* completion tick, or -1 */
} Job;

typedef struct {
    char text[OUT_SIZE];
    int len;
    int truncated;             /* 1 if some output did not fit (Japos) */
} Out;

static Workload wl = { .count = 0, .quantum = 2 };
static int      sim_runs = 0;
static char     last_alg_str[32] = "none";

/* Summary of the last run, shown in 'top' (Japos). */
static struct {
    int    valid;
    int    done;
    int    total;
    double avg_wait;
    double avg_turnaround;
} last;

/* ------------------------------------------------------------------ */
/* Trace event queue (Japos)                                           */
/* The kernel mailbox holds only MAILBOX_SIZE messages, so events are  */
/* queued here and sent a few per module step instead of all at once.  */
/* ------------------------------------------------------------------ */

static char tq[TQ_MAX][TQ_TEXT];
static int  tq_head = 0;
static int  tq_count = 0;
static int  tq_dropped = 0;

static void trace_event(const char *fmt, ...)
{
    va_list ap;
    char *slot;

    if (tq_count >= TQ_MAX) {
        tq_dropped++;
        return;
    }
    slot = tq[(tq_head + tq_count) % TQ_MAX];
    va_start(ap, fmt);
    vsnprintf(slot, TQ_TEXT, fmt, ap);
    va_end(ap);
    tq_count++;
}

/* Sends up to max queued events to the kernel trace. */
static void trace_flush(int self, int max)
{
    while (max-- > 0 && tq_count > 0) {
        if (sys_send(self, PID_KERNEL, MSG_TRACE_LOG, tq[tq_head]) < 0)
            return;                  /* kernel mailbox full: retry next step */
        tq_head = (tq_head + 1) % TQ_MAX;
        tq_count--;
    }
    if (max >= 0 && tq_count == 0 && tq_dropped > 0) {
        char note[TQ_TEXT];
        snprintf(note, sizeof note, "(%d trace event(s) dropped)", tq_dropped);
        if (sys_send(self, PID_KERNEL, MSG_TRACE_LOG, note) >= 0)
            tq_dropped = 0;
    }
}

/* Per-run event recording, switched on only for 'sched run'. */
static int ev_on = 0;
static int ev_count = 0;
static int ev_skipped = 0;

static void run_event(const char *fmt, ...)
{
    char text[TQ_TEXT];
    va_list ap;

    if (!ev_on)
        return;
    if (ev_count >= RUN_EVENTS) {
        ev_skipped++;
        return;
    }
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    trace_event("%s", text);
    ev_count++;
}

/* ------------------------------------------------------------------ */
/* Output buffer                                                       */
/* ------------------------------------------------------------------ */

static void out_vprint(Out *o, int reserve, const char *fmt, va_list ap)
{
    int room = OUT_SIZE - o->len - 1 - reserve;
    int n;

    if (room <= 0) {
        o->truncated = 1;
        return;
    }
    n = vsnprintf(o->text + o->len, (size_t)room + 1, fmt, ap);
    if (n < 0)
        return;
    if (n > room) {
        o->truncated = 1;
        o->len += room;
        o->text[o->len] = '\0';
    } else {
        o->len += n;
    }
}

static void out_print(Out *o, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    out_vprint(o, OUT_RESERVE, fmt, ap);
    va_end(ap);
}

/* Adds a notice if the output hit the IPC payload limit (Japos).
 * Uses the OUT_RESERVE bytes that out_print() always leaves free. */
static void out_finish(Out *o)
{
    int room, n;

    if (!o->truncated)
        return;
    room = OUT_SIZE - o->len - 1;
    n = snprintf(o->text + o->len, (size_t)room + 1,
                 "\n... output truncated: it is longer than one IPC message (%d bytes).\n"
                 "    Use 'sched run <alg>' to see one algorithm in full.\n", OUT_SIZE);
    if (n > 0)
        o->len += (n < room) ? n : room;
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
        j[i].start = -1;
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
                run_event("t=%d preempt P%d (%d left)", t, j[cur].p.pid, j[cur].remaining);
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
                if (j[b].start < 0)
                    j[b].start = t;
                run_event("t=%d dispatch P%d", t, j[b].p.pid);
            }
        }

        /* 4. Run one tick. */
        if (cur >= 0) {
            r->gantt[t] = j[cur].p.pid;
            j[cur].remaining--;
            j[cur].slice++;
            r->busy++;
            if (j[cur].remaining == 0) {
                run_event("t=%d finish P%d", t + 1, j[cur].p.pid);
                j[cur].finish = t + 1;
                done++;
                cur = -1;
            }
        } else {
            r->gantt[t] = IDLE;
        }
        r->ticks = t + 1;
    }

    /* 5. Metrics (Japos):
     *    turnaround = finish - arrival
     *    waiting    = turnaround - burst
     *    response   = first start - arrival
     *    utilization = busy ticks / total ticks, throughput = n / total ticks */
    {
        double wsum = 0.0, tsum = 0.0, rsum = 0.0;
        for (int i = 0; i < n; i++) {
            r->start[i] = j[i].start;
            r->finish[i] = j[i].finish;
            r->turnaround[i] = j[i].finish - j[i].p.arrival;
            r->waiting[i] = r->turnaround[i] - j[i].p.burst;
            r->response[i] = j[i].start - j[i].p.arrival;
            wsum += r->waiting[i];
            tsum += r->turnaround[i];
            rsum += r->response[i];
        }
        if (n > 0) {
            r->avg_wait = wsum / n;
            r->avg_turnaround = tsum / n;
            r->avg_response = rsum / n;
        }
        if (r->ticks > 0) {
            r->utilization = 100.0 * r->busy / r->ticks;
            r->throughput = (double)n / r->ticks;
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

/* Block-style Gantt chart (Japos). Consecutive ticks of one process form
 * one block filled with dots around its label, and tick numbers sit
 * under the block boundaries. Long charts
 * wrap into rows of GANTT_ROW ticks so they fit an 80-column console. */
static void print_gantt_row(Out *o, const Result *r, int from, int to)
{
    static char bar[GANTT_ROW * TICK_WIDTH + 2];
    static char axis[GANTT_ROW * TICK_WIDTH + 8];
    int alen = TICK_WIDTH * (to - from) + 5;
    int bl = 0;
    int t = from;

    memset(axis, ' ', (size_t)alen);
    axis[alen] = '\0';

    bar[bl++] = '|';
    while (t < to) {
        int v = r->gantt[t];
        int s = t;
        int w, L, pad;
        char lab[8];

        while (t < to && r->gantt[t] == v)
            t++;

        w = TICK_WIDTH * (t - s) - 1;
        if (v == IDLE)
            strcpy(lab, "--");
        else
            sprintf(lab, "P%d", v);
        L = (int)strlen(lab);
        pad = (w - L) / 2;

        /* The empty space inside a block is filled with dots, with the
         * label in the middle. */
        for (int k = 0; k < w; k++)
            bar[bl++] = (k >= pad && k < pad + L) ? lab[k - pad] : '.';
        bar[bl++] = '|';

        axis_put(axis, TICK_WIDTH * (s - from), s);
    }
    axis_put(axis, TICK_WIDTH * (to - from), to);
    bar[bl] = '\0';

    /* trim trailing spaces of the axis line */
    for (int k = alen - 1; k >= 0 && axis[k] == ' '; k--)
        axis[k] = '\0';

    out_print(o, "%s\n%s\n", bar, axis);
}

static void print_gantt(Out *o, const Result *r)
{
    for (int from = 0; from < r->ticks; from += GANTT_ROW) {
        int to = from + GANTT_ROW;
        if (to > r->ticks)
            to = r->ticks;
        if (from > 0)
            out_print(o, "\n");
        print_gantt_row(o, r, from, to);
    }
}

/* Per-process timeline (Japos): x axis = time, y axis = PID, one row per
 * process like a project-style Gantt chart.
 *   ### the process is running at that tick
 *   ... the process has arrived and is waiting in the ready queue
 *   (blank) not arrived yet, or already finished
 * Wraps into rows of GANTT_ROW ticks like the block chart. */
static void print_timeline(Out *o, const Result *r)
{
    static char line[16 + GANTT_ROW * TICK_WIDTH + 8];

    out_print(o, "Timeline (x = time, y = PID)   ### running   ... waiting   blank = not arrived / done\n");
    for (int from = 0; from < r->ticks; from += GANTT_ROW) {
        int to = from + GANTT_ROW;
        int len;
        if (to > r->ticks)
            to = r->ticks;

        /* time axis: tick number above each cell */
        len = 6 + TICK_WIDTH * (to - from) + 4;
        memset(line, ' ', (size_t)len);
        line[len] = '\0';
        memcpy(line, "Time", 4);
        for (int t = from; t <= to; t++)
            axis_put(line, 5 + TICK_WIDTH * (t - from), t);
        for (int k = len - 1; k >= 0 && line[k] == ' '; k--)
            line[k] = '\0';
        out_print(o, "\n%s\n", line);

        for (int i = 0; i < wl.count; i++) {
            const Process *p = &wl.procs[i];
            int n = sprintf(line, "P%-4d|", p->pid);
            for (int t = from; t < to; t++) {
                const char *cell = "   ";
                if (r->gantt[t] == p->pid)
                    cell = "###";
                else if (t >= p->arrival && t < r->finish[i])
                    cell = "...";
                memcpy(line + n, cell, 3);
                line[n + 3] = '|';
                n += TICK_WIDTH;
            }
            line[n] = '\0';
            out_print(o, "%s\n", line);
        }
    }
}

static void print_table(Out *o, const Result *r)
{
    out_print(o, "PID   Arrival  Burst  Priority  Start  Finish  Response  Waiting  Turnaround\n");
    for (int i = 0; i < wl.count; i++) {
        const Process *p = &wl.procs[i];
        out_print(o, "P%-4d %-8d %-6d %-9d %-6d %-7d %-9d %-8d %d\n",
                  p->pid, p->arrival, p->burst, p->priority, r->start[i],
                  r->finish[i], r->response[i], r->waiting[i], r->turnaround[i]);
    }
    out_print(o, "Average waiting time: %.2f    Average turnaround time: %.2f\n",
              r->avg_wait, r->avg_turnaround);
    out_print(o, "Average response time: %.2f   CPU utilization: %.1f%% (%d busy of %d ticks)\n",
              r->avg_response, r->utilization, r->busy, r->ticks);
    out_print(o, "Throughput: %.3f processes per tick (%d processes in %d ticks)\n",
              r->throughput, wl.count, r->ticks);
}

static void remember_run(Algorithm alg, const Result *r)
{
    snprintf(last_alg_str, sizeof(last_alg_str), "%s", alg_name[alg]);
    last.valid = 1;
    last.total = wl.count;
    last.done = 0;
    for (int i = 0; i < wl.count; i++)
        if (r->finish[i] >= 0)
            last.done++;
    last.avg_wait = r->avg_wait;
    last.avg_turnaround = r->avg_turnaround;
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

/* 'sched run <alg>': one algorithm, with dispatch/preempt/finish events
 * sent to the kernel trace (Japos). */
static void run_one(Out *o, Algorithm alg)
{
    static Result r;

    trace_event("start %s Q=%d jobs=%d", alg_name[alg], wl.quantum, wl.count);
    ev_on = 1;
    ev_count = 0;
    ev_skipped = 0;
    simulate(alg, &r);
    ev_on = 0;
    if (ev_skipped > 0)
        trace_event("(%d more %s events not logged)", ev_skipped, alg_name[alg]);
    trace_event("done %s avgW=%.2f avgTAT=%.2f avgR=%.2f", alg_name[alg],
                r.avg_wait, r.avg_turnaround, r.avg_response);

    out_print(o, "\n%s  (quantum = %d)\n", alg_name[alg], wl.quantum);
    print_gantt(o, &r);
    out_print(o, "\n");
    print_timeline(o, &r);
    out_print(o, "\n");
    print_table(o, &r);
    remember_run(alg, &r);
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
        "  sched remove <pid>                             remove one process\n"
        "  sched list                                     show the workload\n"
        "  sched load [demo|convoy|starve|rr]             load a preset workload (default: demo)\n"
        "  sched load <file.txt>                          load a workload file (pid arrival burst priority per line)\n"
        "  sched presets                                  describe the preset workloads\n"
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
    out_print(o, "%d process(es), quantum = %d\n", wl.count, wl.quantum);
}

/* Checks one row; returns NULL if valid, otherwise the error text. */
static const char *check_process(const Workload *w, int pid, int arrival, int burst, int priority)
{
    if (w->count >= MAX_JOBS)
        return "the workload is full (16 processes)";
    if (pid < 1 || pid > 99)
        return "PID must be between 1 and 99";
    if (arrival < 0 || arrival > 100)
        return "arrival time must be between 0 and 100";
    if (burst < 1 || burst > 50)
        return "burst time must be between 1 and 50";
    if (priority < 0 || priority > 99)
        return "priority must be between 0 and 99";
    for (int i = 0; i < w->count; i++)
        if (w->procs[i].pid == pid)
            return "that PID already exists";
    return NULL;
}

static void push_process(Workload *w, int pid, int arrival, int burst, int priority)
{
    w->procs[w->count].pid = pid;
    w->procs[w->count].arrival = arrival;
    w->procs[w->count].burst = burst;
    w->procs[w->count].priority = priority;
    w->count++;
}

static int add_process(int pid, int arrival, int burst, int priority, Out *o)
{
    const char *err = check_process(&wl, pid, arrival, burst, priority);
    if (err) {
        out_print(o, "Error: %s.\n", err);
        return 0;
    }
    push_process(&wl, pid, arrival, burst, priority);
    sort_workload();
    out_print(o, "Added P%d.\n", pid);
    return 1;
}

static void cmd_remove(Out *o, int pid)
{
    for (int i = 0; i < wl.count; i++) {
        if (wl.procs[i].pid == pid) {
            memmove(&wl.procs[i], &wl.procs[i + 1],
                    (size_t)(wl.count - i - 1) * sizeof(Process));
            wl.count--;
            out_print(o, "Removed P%d. %d process(es) left.\n", pid, wl.count);
            trace_event("remove P%d -> %d jobs", pid, wl.count);
            return;
        }
    }
    out_print(o, "Error: P%d is not in the workload.\n", pid);
}

/* ---- Preset workloads (Japos) ---------------------------------------- */

static int load_ok;     /* set to 1 when a load really changed the workload */

typedef struct {
    const char *name;
    const char *about;
    int         count;
    int         rows[8][4];        /* pid, arrival, burst, priority */
} Preset;

static const Preset presets[] = {
    { "demo",   "the four-process example used in class", 4,
      { {1, 0, 5, 2}, {2, 2, 3, 4}, {3, 3, 1, 5}, {4, 4, 8, 1} } },
    { "convoy", "one long job first: FCFS convoy effect vs SJF/SRT", 4,
      { {1, 0, 20, 1}, {2, 1, 2, 3}, {3, 2, 2, 2}, {4, 3, 1, 4} } },
    { "starve", "low-priority P2 keeps losing to new high-priority jobs", 6,
      { {1, 0, 4, 5}, {2, 1, 3, 1}, {3, 2, 4, 4}, {4, 5, 4, 5}, {5, 9, 4, 4}, {6, 13, 3, 5} } },
    { "rr",     "mixed bursts for trying different RR quanta", 5,
      { {1, 0, 6, 1}, {2, 0, 3, 1}, {3, 1, 8, 1}, {4, 2, 4, 1}, {5, 3, 2, 1} } },
};
#define PRESET_COUNT ((int)(sizeof presets / sizeof presets[0]))

static void cmd_presets(Out *o)
{
    out_print(o, "Preset workloads (sched load <name>):\n");
    for (int i = 0; i < PRESET_COUNT; i++)
        out_print(o, "  %-7s %d processes - %s\n", presets[i].name, presets[i].count,
                  presets[i].about);
}

static int load_preset(const char *name, Out *o)
{
    for (int i = 0; i < PRESET_COUNT; i++) {
        if (strcmp(name, presets[i].name) != 0)
            continue;
        wl.count = 0;
        for (int k = 0; k < presets[i].count; k++)
            push_process(&wl, presets[i].rows[k][0], presets[i].rows[k][1],
                         presets[i].rows[k][2], presets[i].rows[k][3]);
        sort_workload();
        load_ok = 1;
        out_print(o, "Loaded preset '%s' (%d processes): %s.\n", presets[i].name,
                  wl.count, presets[i].about);
        cmd_list(o);
        return 1;
    }
    return 0;
}

/* ---- Workload file (Japos) --------------------------------------------
 * One process per line: <pid> <arrival> <burst> <priority>
 * Blank lines and lines starting with '#' are ignored. Commas are allowed
 * as separators. A bad line rejects the whole file and keeps the old
 * workload, so a typo never leaves a half-loaded workload.              */
static int load_file(const char *path, Out *o)
{
    static Workload tmp;
    char line[128];
    int lineno = 0;
    FILE *f = fopen(path, "r");

    if (!f)
        return 0;

    tmp.count = 0;
    tmp.quantum = wl.quantum;
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        int a1, a2, a3, a4;
        const char *err;

        lineno++;
        for (char *c = line; *c; c++)
            if (*c == ',' || *c == '\t' || *c == '\r' || *c == '\n')
                *c = ' ';
        while (*p == ' ')
            p++;
        if (*p == '\0' || *p == '#')
            continue;
        if (*p == 'P' || *p == 'p')
            p++;                        /* accept "P1 0 5 2" too */
        if (sscanf(p, "%d %d %d %d", &a1, &a2, &a3, &a4) != 4) {
            out_print(o, "Error in %s line %d: expected <pid> <arrival> <burst> <priority>.\n",
                      path, lineno);
            out_print(o, "Workload not changed.\n");
            fclose(f);
            return 1;
        }
        err = check_process(&tmp, a1, a2, a3, a4);
        if (err) {
            out_print(o, "Error in %s line %d: %s.\n", path, lineno, err);
            out_print(o, "Workload not changed.\n");
            fclose(f);
            return 1;
        }
        push_process(&tmp, a1, a2, a3, a4);
    }
    fclose(f);

    if (tmp.count == 0) {
        out_print(o, "Error: %s has no processes. Workload not changed.\n", path);
        return 1;
    }
    wl = tmp;
    sort_workload();
    load_ok = 1;
    out_print(o, "Loaded %d process(es) from %s.\n", wl.count, path);
    cmd_list(o);
    return 1;
}

static void cmd_load(Out *o, const char *arg)
{
    if (arg[0] == '\0') {
        load_preset("demo", o);
        return;
    }
    if (load_preset(arg, o))
        return;
    if (load_file(arg, o))
        return;
    out_print(o, "Error: '%s' is not a preset or a readable file.\n", arg);
    cmd_presets(o);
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
    static Result r, best_r;
    int best = 0;
    double best_wait = 0.0;

    trace_event("start COMPARE Q=%d jobs=%d", wl.quantum, wl.count);
    out_print(o, "Comparison on the same workload (quantum = %d)\n", wl.quantum);
    out_print(o, "\n%-10s %-10s %-15s %-14s %-9s %s\n", "Algorithm", "Avg wait",
              "Avg turnaround", "Avg response", "CPU util", "Total ticks");
    for (int a = 0; a < ALG_COUNT; a++) {
        char util[16];
        simulate((Algorithm)a, &r);
        snprintf(util, sizeof util, "%.1f%%", r.utilization);
        out_print(o, "%-10s %-10.2f %-15.2f %-14.2f %-9s %d\n", alg_name[a], r.avg_wait,
                  r.avg_turnaround, r.avg_response, util, r.ticks);
        trace_event("%s avgW=%.2f avgTAT=%.2f avgR=%.2f", alg_name[a], r.avg_wait,
                    r.avg_turnaround, r.avg_response);
        if (a == 0 || r.avg_wait < best_wait) {
            best = a;
            best_wait = r.avg_wait;
            best_r = r;
        }
    }
    out_print(o, "Lowest average waiting time: %s (%.2f)\n", alg_name[best], best_wait);
    trace_event("compare best: %s avgW=%.2f", alg_name[best], best_wait);
    remember_run((Algorithm)best, &best_r);
    snprintf(last_alg_str, sizeof(last_alg_str), "COMPARE best=%s", alg_name[best]);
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
        else if (add_process(a1, a2, a3, a4, o))
            trace_event("add P%d arr=%d burst=%d prio=%d", a1, a2, a3, a4);
    } else if (strcmp(cmd, "remove") == 0 || strcmp(cmd, "rm") == 0) {
        const char *s;
        if (sscanf(p, "%*s %15s", cmd) != 1)
            out_print(o, "Usage: sched remove <pid>\n");
        else {
            s = (cmd[0] == 'P' || cmd[0] == 'p') ? cmd + 1 : cmd;
            cmd_remove(o, atoi(s));
        }
    } else if (strcmp(cmd, "list") == 0) {
        cmd_list(o);
    } else if (strcmp(cmd, "load") == 0) {
        char arg[PATH_LEN] = "";
        sscanf(p, "%*s %63s", arg);
        load_ok = 0;
        cmd_load(o, arg);
        if (load_ok)
            trace_event("load %s -> %d jobs", arg[0] ? arg : "demo", wl.count);
    } else if (strcmp(cmd, "presets") == 0) {
        cmd_presets(o);
    } else if (strcmp(cmd, "clear") == 0) {
        wl.count = 0;
        out_print(o, "Workload cleared.\n");
        trace_event("workload cleared");
    } else if (strcmp(cmd, "quantum") == 0) {
        if (sscanf(p, "%*s %d", &q) != 1 || q < 1 || q > 20)
            out_print(o, "Usage: sched quantum <1-20>\n");
        else {
            wl.quantum = q;
            out_print(o, "Quantum set to %d.\n", q);
            trace_event("quantum set to %d", q);
        }
    } else if (strcmp(cmd, "run") == 0) {
        char name[16] = "";
        if (wl.count == 0)
            out_print(o, "Workload is empty. Use 'sched load' first.\n");
        else if (sscanf(p, "%*s %15s", name) != 1 || !parse_algorithm(name, &alg))
            out_print(o, "Usage: sched run <fcfs|sjf|srt|prio|rr|mlfq>\n");
        else {
            run_one(o, alg);
            sim_runs++;
        }
    } else if (strcmp(cmd, "compare") == 0) {
        if (wl.count == 0)
            out_print(o, "Workload is empty. Use 'sched load' first.\n");
        else {
            cmd_compare(o);
            sim_runs++;
        }
    } else {
        out_print(o, "Unknown sched command '%s'. Try 'sched help'.\n", cmd);
    }
    out_finish(o);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Kernel IPC Module Task Entry Point (Japos)                          */
/* ------------------------------------------------------------------ */

static void send_top_line(int self)
{
    char metrics[128];

    if (last.valid)
        snprintf(metrics, sizeof(metrics),
                 "sched: %d job(s) Q=%d | last %s: done %d/%d avgW %.2f avgTAT %.2f | runs %d",
                 wl.count, wl.quantum, last_alg_str, last.done, last.total,
                 last.avg_wait, last.avg_turnaround, sim_runs);
    else
        snprintf(metrics, sizeof(metrics),
                 "sched: %d job(s) Q=%d | no runs yet", wl.count, wl.quantum);
    sys_send(self, PID_KERNEL, MSG_TOP_REPLY, metrics);
}

void sched_mod_task(int self)
{
    static Out o;
    static int started = 0;
    Message    m;

    if (!started) {
        started = 1;
        trace_event("module started (pid %d)", self);
        send_top_line(self);
    }

    /* Send a few queued trace events per step so the kernel mailbox
     * (MAILBOX_SIZE slots) never overflows. */
    trace_flush(self, TQ_PER_STEP);

    /* Block on the mailbox only when no trace events are left to send;
     * otherwise stay READY so the next step can keep flushing. */
    if (!sys_recv(self, &m, tq_count == 0))
        return;
    if (m.type != MSG_MODULE_CMD)
        return;

    o.len       = 0;
    o.truncated = 0;
    o.text[0]   = '\0';
    sched_command(m.payload, &o);

    /* 1. Reply to the shell with the Gantt chart / metrics table */
    sys_send(self, m.sender, MSG_SCHED_RESULT, o.text);

    /* 2. Update this module's line in 'top' */
    send_top_line(self);

    /* 3. Start sending this command's trace events */
    trace_flush(self, TQ_PER_STEP);
}
