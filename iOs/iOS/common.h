/* ===================================================================
 *  common.h  -  definitions shared by the kernel, the shell and EVERY
 *  module.  This is the team's contract: if you change something here,
 *  tell everyone and rebuild everything.
 *  Owner: Surban (Project Lead / System Integrator)
 * =================================================================== */
#ifndef COMMON_H
#define COMMON_H

/* ---- system constants (named, so a defense tweak is a one-line edit) ---- */
#define NUM_CPUS      1       /* virtual CPUs. Try 2 and watch top/ps change */
#define TICK_RATE_HZ  10      /* simulated timer ticks per second            */
#define MAX_PROCS     16      /* slot 0 is the kernel -> 15 usable PIDs      */
#define NAME_LEN      16      /* process / module name, incl. '\0'           */
#define MAILBOX_SIZE  8       /* messages queued per process                 */
#define MAX_PAYLOAD   4096    /* bytes of text/data carried by one message   */

#define PID_KERNEL    0       /* messages sent to PID 0 go to the kernel     */

/* ---- message types ------------------------------------------------------
 * Requests to the kernel carry their arguments as text in the payload,
 * exactly as typed after the command word (e.g. "step 3" -> payload "3").
 * -------------------------------------------------------------------- */
typedef enum {
    MSG_NONE = 0,

    /* shell -> kernel requests */
    MSG_PS_REQ,          /* payload: "" or "<pid>"                     */
    MSG_TOP_REQ,
    MSG_TIME_REQ,
    MSG_MEM_REQ,
    MSG_TRACE_REQ,       /* payload: "", "on", "off" or "<N>"          */
    MSG_PAUSE_REQ,
    MSG_STEP_REQ,        /* payload: "" or "<n>"                       */
    MSG_RESUME_REQ,
    MSG_SPAWN_REQ,       /* payload: "<name> [burst_ticks]"            */
    MSG_KILL_REQ,        /* payload: "<pid>"                           */
    MSG_RUN_REQ,         /* payload: "<module>"                        */
    MSG_SHUTDOWN_REQ,

    /* kernel -> anyone */
    MSG_REPLY,           /* payload: text for the shell to print       */

    /* shell -> module */
    MSG_MODULE_CMD,      /* payload: the full command line as typed    */

    /* module -> kernel / shell (names taken from Fig. 4.2 of the proposal) */
    MSG_TRACE_LOG,       /* module -> kernel: append payload to trace  */
    MSG_TOP_REPLY,       /* module -> kernel: payload = its line in top */
    MSG_SCHED_RESULT     /* module -> shell : text to print (Gantt...) */
} MsgType;

/* ---- the one and only IPC message format ------------------------------- */
typedef struct {
    int           type;                 /* MsgType                          */
    int           sender;               /* PID of the sender                */
    int           receiver;             /* PID of the receiver              */
    int           length;               /* strlen(payload)                  */
    unsigned long tick;                 /* kernel tick when it was sent     */
    char          payload[MAX_PAYLOAD]; /* '\0'-terminated text             */
} Message;

#endif /* COMMON_H */
