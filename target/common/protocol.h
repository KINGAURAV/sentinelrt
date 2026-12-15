/*
 * SentinelRT wire protocol between workloads and the supervisor.
 *
 * Transport: QNX synchronous message passing (MsgSend / MsgReceive / MsgReply).
 * The supervisor registers the name "sentinel" with name_attach(); workloads
 * connect with name_open(). The reply to every heartbeat carries the current
 * system mode, so a workload learns about degradation on its very next cycle
 * without any polling or extra IPC.
 */
#ifndef SENTINEL_PROTOCOL_H
#define SENTINEL_PROTOCOL_H

#include <stdint.h>
#include <sys/iomsg.h>      /* _IO_MAX: our message types sit above resmgr types */
#include <sys/neutrino.h>   /* _PULSE_CODE_MINAVAIL */

#define SENTINEL_NAME            "sentinel"
#define SENTINEL_MAX_WORKLOADS   16
#define SENTINEL_NAME_LEN        32

/* Message types (first uint16_t of every message). */
#define SENTINEL_MSG_REGISTER    (_IO_MAX + 1)
#define SENTINEL_MSG_HEARTBEAT   (_IO_MAX + 2)
#define SENTINEL_MSG_EVENT       (_IO_MAX + 3)   /* workload -> supervisor log */
#define SENTINEL_GATE_PROPOSE    (_IO_MAX + 10)  /* policy -> safety gate      */

#define SENTINEL_GATE_NAME       "sentinel-gate"

/* Pulse codes used inside the supervisor. */
#define SENTINEL_PULSE_TICK      (_PULSE_CODE_MINAVAIL + 0)  /* watchdog tick       */
#define SENTINEL_PULSE_CHILD     (_PULSE_CODE_MINAVAIL + 1)  /* a workload exited   */

/* Pulse code used inside each workload for its periodic release timer. */
#define SENTINEL_PULSE_PERIOD    (_PULSE_CODE_MINAVAIL + 2)

/* Supervisor: SIGTERM/SIGINT/SIGHUP received -> orderly shutdown. */
#define SENTINEL_PULSE_SHUTDOWN  (_PULSE_CODE_MINAVAIL + 3)

/* Supervisor: a command arrived on /dev/sentinel/ctl. */
#define SENTINEL_PULSE_CMD       (_PULSE_CODE_MINAVAIL + 4)

/* Heartbeat flags. */
#define SENTINEL_HB_BUSY         0x1u   /* mid-task: not a safe point for swaps */

typedef enum {
    SENTINEL_ROLE_ACTIVE = 0,   /* output is used by the system              */
    SENTINEL_ROLE_SHADOW = 1,   /* candidate: does the work, publishes nothing */
} sentinel_role_t;

typedef enum {
    SENTINEL_MODE_NOMINAL  = 0,  /* everything healthy, AI path allowed      */
    SENTINEL_MODE_DEGRADED = 1,  /* a mission workload is unhealthy: fallback */
    SENTINEL_MODE_SAFE     = 2,  /* a safety workload is unhealthy: stop      */
} sentinel_mode_t;

typedef enum {
    SENTINEL_CRIT_SAFETY      = 0,
    SENTINEL_CRIT_MISSION     = 1,
    SENTINEL_CRIT_BEST_EFFORT = 2,
} sentinel_crit_t;

typedef struct {
    uint16_t type;              /* SENTINEL_MSG_REGISTER */
    uint16_t reserved;
    int32_t  pid;
    char     name[SENTINEL_NAME_LEN];
} sentinel_register_msg_t;

typedef struct {
    uint16_t type;              /* SENTINEL_MSG_HEARTBEAT */
    uint16_t reserved;
    int32_t  workload_id;
    uint64_t seq;
    uint64_t t_release_ns;      /* ideal release time (start + k * period)   */
    uint64_t t_wake_ns;         /* when the thread actually started running  */
    uint64_t t_done_ns;         /* when the cycle's work finished            */
    uint32_t flags;             /* SENTINEL_HB_*                              */
    uint32_t reserved2;
} sentinel_heartbeat_msg_t;

/* A workload-reported event, logged by the supervisor as
 * {"t":..,"ev":"wl","w":"<name>",<text>}; text is a JSON object body. */
typedef struct {
    uint16_t type;              /* SENTINEL_MSG_EVENT */
    uint16_t reserved;
    int32_t  workload_id;
    char     text[224];
} sentinel_event_msg_t;

/* Safety gate: the policy proposes, the gate decides. */
enum {
    GATE_RULE_VMAX    = 1u << 0,   /* above absolute speed limit              */
    GATE_RULE_STOP    = 1u << 1,   /* cannot stop before the nearest obstacle */
    GATE_RULE_HUMAN   = 1u << 2,   /* human-proximity speed zone              */
    GATE_RULE_DEADMAN = 1u << 3,   /* no fresh proposal: controlled stop      */
    GATE_RULE_ACCEL   = 1u << 4,   /* acceleration limit (smoothing)          */
};

typedef struct {
    uint16_t type;              /* SENTINEL_GATE_PROPOSE */
    uint16_t reserved;
    uint32_t seq;
    double   v_mps;             /* proposed velocity */
    uint64_t t_ns;
} gate_propose_msg_t;

typedef struct {
    double   v_allowed;         /* what the gate will allow right now */
    uint32_t rules;             /* GATE_RULE_* that limited it        */
    uint32_t reserved;
} gate_reply_t;

typedef struct {
    int32_t  workload_id;       /* -1 if registration was rejected; may change
                                   on promotion (client must adopt it)        */
    int32_t  mode;              /* sentinel_mode_t                            */
    int32_t  role;              /* sentinel_role_t                            */
    int32_t  prio;              /* scheduling the client must run with        */
    uint32_t runmask;
    uint32_t reserved;
} sentinel_reply_t;

#endif /* SENTINEL_PROTOCOL_H */
