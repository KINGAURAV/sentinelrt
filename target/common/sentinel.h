/*
 * libsentinel: the small client library every supervised workload links.
 *
 *   sentinel_ctx_t s;
 *   sentinel_init(&s, "perception");        // sched params, timer, register
 *   for (;;) {
 *       sentinel_wait_period(&s);           // blocks until next release
 *       ... do the cycle's work ...
 *       int mode = sentinel_heartbeat(&s);  // report timing, learn mode
 *   }
 *
 * Scheduling parameters come from environment variables the supervisor sets
 * when it spawns the workload (generated from the manifest by sentinelc):
 *   SENTINEL_WORKLOAD   workload name
 *   SENTINEL_PRIO       SCHED_FIFO priority
 *   SENTINEL_RUNMASK    CPU runmask, e.g. 0x1 = core 0 only
 *   SENTINEL_PERIOD_US  release period
 *   SENTINEL_ROLE       "shadow" for a rollout candidate (default: active)
 * Command-line defaults are used when a variable is absent, so every workload
 * can also run standalone without the supervisor.
 */
#ifndef SENTINEL_H
#define SENTINEL_H

#include <stdint.h>
#include <time.h>
#include "protocol.h"

typedef struct {
    char      name[SENTINEL_NAME_LEN];
    int       prio;
    uint32_t  runmask;
    uint64_t  period_ns;

    int       sup_coid;          /* connection to supervisor, -1 = standalone */
    int32_t   workload_id;

    int       chid;              /* private channel for the period timer      */
    int       timer_coid;
    timer_t   timer_id;

    uint64_t  t0_ns;             /* first release                              */
    uint64_t  seq;               /* current cycle number                       */
    uint64_t  t_release_ns;
    uint64_t  t_wake_ns;
    int       last_mode;
    int       role;              /* sentinel_role_t, may change on promotion  */
    uint32_t  flags;             /* SENTINEL_HB_* sent with the next heartbeat */
} sentinel_ctx_t;

/* Monotonic clock in nanoseconds. */
uint64_t sentinel_now_ns(void);

/* Apply SCHED_FIFO priority and CPU runmask to the calling thread. */
int sentinel_apply_sched(int prio, uint32_t runmask);

/* Read env, apply scheduling, create the period timer, connect + register. */
int sentinel_init(sentinel_ctx_t *ctx, const char *default_name,
                  int default_prio, uint64_t default_period_us);

/* Block until the next periodic release. Returns 0 on success. */
int sentinel_wait_period(sentinel_ctx_t *ctx);

/* Report this cycle's timing; returns the current sentinel_mode_t. */
int sentinel_heartbeat(sentinel_ctx_t *ctx);

/* Mark whether the workload is mid-task (not a safe point for model swaps). */
void sentinel_set_busy(sentinel_ctx_t *ctx, int busy);

/* True if this instance's output should be used (not a shadow candidate). */
static inline int sentinel_is_active(const sentinel_ctx_t *ctx)
{
    return ctx->role == SENTINEL_ROLE_ACTIVE;
}

/* Report an application event to the supervisor's log (JSON object body,
 * e.g. "\"kind\":\"x\",\"n\":3"). Non-blocking for the caller's timing:
 * one short MsgSend. Returns 0 on success. */
int sentinel_event(sentinel_ctx_t *ctx, const char *fmt, ...);

/* Emit a user event into the QNX kernel trace (visible to tracelogger). */
void sentinel_trace(int code, const char *fmt, ...);

/* User trace event codes (offsets from _NTO_TRACE_USERFIRST). */
enum {
    SENTINEL_TRACE_RELEASE   = 0,
    SENTINEL_TRACE_DONE      = 1,
    SENTINEL_TRACE_MISS      = 2,
    SENTINEL_TRACE_MODE      = 3,
    SENTINEL_TRACE_RESTART   = 4,
    SENTINEL_TRACE_FAULT     = 5,
    SENTINEL_TRACE_ROLLOUT   = 6,
};

#endif /* SENTINEL_H */
