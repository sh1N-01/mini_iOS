/* ===================================================================
 *  kernel.h  -  Internal kernel structures and cross-module interfaces.
 * =================================================================== */
#ifndef KERNEL_H
#define KERNEL_H

#include <stddef.h>
#include "common.h"

#define CMD_MAX        128                   /* longest command line      */
#define TICK_MS        (1000 / TICK_RATE_HZ) /* milliseconds per tick     */
#define HOST_CYCLE_MS  10                    /* main-loop pacing          */
#define MAX_MODULES    8
#define TRACE_SIZE     64                    /* events kept in the log    */
#define TRACE_LINE     96
#define MAX_STEPS      6                     /* max steps in scripted job */
#define PF_SYSTEM      0x1                   /* PCB flag: system task     */
#define MEM_BLOCKS     32                    /* fixed blocks in the pool  */
#define MEM_BLOCK_SIZE 64                    /* bytes per block (display) */
#define PROC_ERR_FULL  -1                    /* proc_create: no PCB slot  */
#define PROC_ERR_NOMEM -2                    /* proc_create: out of memory*/

/* ------------------------------------------------------------------ */
/*  Core Kernel Types                                                  */
/* ------------------------------------------------------------------ */
typedef enum {
    STATE_FREE = 0,
    STATE_NEW,
    STATE_READY,
    STATE_RUNNING,
    STATE_BLOCKED,
    STATE_EXIT
} ProcState;

typedef enum {
    WF_NONE = 0,
    WF_MAILBOX,
    WF_KEYBOARD,
    WF_IO
} WaitFor;

typedef enum {
    EXEC_RUNNING = 0,
    EXEC_PAUSED,
    EXEC_STEPPING
} ExecMode;

typedef enum {
    STEP_CPU = 0,
    STEP_IO_WAIT
} StepKind;

typedef struct {
    StepKind kind;
    int      ticks;
} TaskStep;

typedef void (*TaskFn)(int self);   /* a native task = one step per dispatch */

typedef struct {                    /* Process Control Block */
    int           pid;
    char          name[NAME_LEN];
    ProcState     state;
    WaitFor       waiting_for;      /* what a BLOCKED process waits on       */
    unsigned long cpu_ticks;        /* total CPU ticks consumed              */
    int           quantum_used;     /* ticks used in current RR time slice   */
    int           flags;            /* PF_SYSTEM                             */
    TaskFn        entry;            /* NULL = scripted process               */

    /* Scripted workload state */
    int           burst_left;       /* remaining CPU ticks for scripted task */
    TaskStep      steps[MAX_STEPS]; /* sequence of CPU / IO_WAIT steps       */
    int           step_count;
    int           cur_step;
    int           step_ticks_left;
    int           io_wait_left;     /* ticks left if blocked on WF_IO        */

    /* Memory hook (Yee) */
    int           mem_blocks;       /* memory blocks held                    */
} Pcb;

typedef struct {                    /* per-process mailbox (ring buffer)     */
    Message q[MAILBOX_SIZE];
    int     head;
    int     count;
} Mailbox;

typedef struct {                    /* one virtual CPU                       */
    Pcb          *current;
    unsigned long busy_ticks;
    unsigned long total_ticks;
} Cpu;

typedef struct {                    /* module registry entry                 */
    const char *name;               /* what you type after 'run'             */
    TaskFn      entry;              /* the module's task function            */
    const char *command;            /* first word of the module's cmds       */
    int         pid;                /* 0 = not running                       */
} Module;

/* ------------------------------------------------------------------ */
/*  Shared Kernel State & Lookup Tables                                */
/* ------------------------------------------------------------------ */
extern const char *const state_str[];
extern const char *const wait_str[];
extern const char *const mode_str[];

extern Pcb      pcb[MAX_PROCS];
extern Mailbox  mbox[MAX_PROCS];
extern Cpu      cpus[NUM_CPUS];
extern ExecMode exec_mode;
extern int      steps_left;
extern int      kernel_alive;
extern int      shell_pid;
extern char     module_metrics[128];

/* ------------------------------------------------------------------ */
/*  Utilities (main.c)                                                 */
/* ------------------------------------------------------------------ */
void  bprintf(char *buf, size_t size, const char *fmt, ...);
char *trim(char *s);

/* ------------------------------------------------------------------ */
/*  Process Table & Lifecycle (proc.c - Parañaque)                     */
/* ------------------------------------------------------------------ */
void proc_table_init(void);
int  proc_pid_alive(int pid);
void proc_set_state(Pcb *p, ProcState next_state);
void proc_wake(Pcb *p);
int  proc_create(const char *name, TaskFn entry, int flags, int burst, int mem_blocks);
int  proc_spawn_scripted(const char *arg, char *out, size_t size);
void proc_terminate(int pid);
void proc_step_scripted(Pcb *p);
void proc_tick_io_waits(void);
void cmd_ps(const char *arg, char *out, size_t size);
void cmd_spawn(const char *arg, char *out, size_t size);
void cmd_kill(const char *arg, char *out, size_t size);

/* ------------------------------------------------------------------ */
/*  Timer & Core Round Robin Scheduler (sched.c - Parañaque)           */
/* ------------------------------------------------------------------ */
void          timer_init(void);
unsigned long timer_get_ticks(void);
double        timer_get_uptime_sec(void);
void          cmd_time(char *out, size_t size);

void sched_init(void);
void sched_tick(void);
void sched_service_system_tasks(void);

/* ------------------------------------------------------------------ */
/*  IPC, Trace, Memory, Top & Module Hook (kernel_ops.c - Yee)         */
/* ------------------------------------------------------------------ */
void    trace_log(const char *fmt, ...);
void    cmd_trace(const char *arg, char *out, size_t size);
void    cmd_top(char *out, size_t size);
void    cmd_mem(char *out, size_t size);

void    mem_init(void);
int     mem_alloc(int pid, int n);   /* 0 = ok, -1 = not enough free blocks */
int     mem_free(int pid);           /* returns number of blocks released   */
int     mem_used(void);

int     mb_push(Mailbox *mb, const Message *m);
int     mb_pop(Mailbox *mb, Message *m);
int     ipc_deliver(Message *m);
int     ipc_send_text(int from, int to, int type, const char *text);
void    ipc_reply(int to, const char *text);

int     module_register(const char *name, TaskFn entry, const char *command);
Module *module_find(const char *name);
void    module_list(char *buf, size_t size);
void    module_notify_exit(int pid);

/* ------------------------------------------------------------------ */
/*  Syscall Layer (exposed to user-level shell & modules)              */
/* ------------------------------------------------------------------ */
void        sys_block(int self, WaitFor why);
int         sys_send(int self, int to, int type, const char *text);
int         sys_recv(int self, Message *out, int block);
void        sys_exit(int self);
int         sys_readline(char *buf, size_t size);
const char *sys_peek_line(void);
int         sys_lookup_command(const char *word);
void        sys_list_modules(char *buf, size_t size);

/* ------------------------------------------------------------------ */
/*  User-Level Task Entry Points                                       */
/* ------------------------------------------------------------------ */
void shell_task(int self);
void sched_mod_task(int self);
void boot_splash(int n);

#endif /* KERNEL_H */