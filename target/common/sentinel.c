#include "sentinel.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/dispatch.h>   /* name_open */
#include <sys/neutrino.h>   /* ChannelCreate, ConnectAttach, MsgSend, ThreadCtl */
#include <sys/siginfo.h>    /* SIGEV_PULSE_INIT */
#include <sys/trace.h>      /* trace_vnlogf, _NTO_TRACE_USERFIRST */

uint64_t sentinel_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int sentinel_apply_sched(int prio, uint32_t runmask)
{
    struct sched_param sp = { .sched_priority = prio };
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != 0) {
        fprintf(stderr, "sentinel: pthread_setschedparam(%d): %s\n", prio, strerror(rc));
        return -1;
    }
    if (runmask != 0) {
        /* QNX-specific: restrict this thread (and threads it creates) to the
         * given CPUs. This is how SentinelRT isolates safety workloads on
         * reserved cores when adaptive partitioning is not available.
         * Applies to the calling thread; call before creating worker threads
         * (or call again from each worker) so they stay on the same cores. */
        if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)runmask) == -1) {
            perror("sentinel: ThreadCtl(_NTO_TCTL_RUNMASK)");
            return -1;
        }
    }
    return 0;
}

static const char *env_or(const char *key, const char *fallback)
{
    const char *v = getenv(key);
    return (v && *v) ? v : fallback;
}

int sentinel_init(sentinel_ctx_t *ctx, const char *default_name,
                  int default_prio, uint64_t default_period_us)
{
    memset(ctx, 0, sizeof *ctx);
    ctx->sup_coid = -1;
    ctx->workload_id = -1;
    ctx->last_mode = SENTINEL_MODE_NOMINAL;

    snprintf(ctx->name, sizeof ctx->name, "%s", env_or("SENTINEL_WORKLOAD", default_name));
    ctx->prio      = atoi(env_or("SENTINEL_PRIO", "0"));
    ctx->runmask   = (uint32_t)strtoul(env_or("SENTINEL_RUNMASK", "0"), NULL, 0);
    uint64_t per_us = strtoull(env_or("SENTINEL_PERIOD_US", "0"), NULL, 0);
    ctx->role = strcmp(env_or("SENTINEL_ROLE", "active"), "shadow") == 0
              ? SENTINEL_ROLE_SHADOW : SENTINEL_ROLE_ACTIVE;
    if (ctx->prio == 0)  ctx->prio = default_prio;
    if (per_us == 0)     per_us = default_period_us;
    ctx->period_ns = per_us * 1000ull;

    if (sentinel_apply_sched(ctx->prio, ctx->runmask) != 0)
        return -1;

    /* Private channel + side-channel connection for the periodic timer pulse. */
    ctx->chid = ChannelCreate(0);
    if (ctx->chid == -1) { perror("sentinel: ChannelCreate"); return -1; }
    ctx->timer_coid = ConnectAttach(0, 0, ctx->chid, _NTO_SIDE_CHANNEL, 0);
    if (ctx->timer_coid == -1) { perror("sentinel: ConnectAttach"); return -1; }

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, ctx->timer_coid, ctx->prio, SENTINEL_PULSE_PERIOD, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &ctx->timer_id) == -1) {
        perror("sentinel: timer_create");
        return -1;
    }

    /* Connect to the supervisor if it is running; otherwise run standalone. */
    ctx->sup_coid = name_open(SENTINEL_NAME, 0);
    if (ctx->sup_coid != -1) {
        sentinel_register_msg_t reg = { .type = SENTINEL_MSG_REGISTER, .pid = getpid() };
        snprintf(reg.name, sizeof reg.name, "%s", ctx->name);
        sentinel_reply_t rep;
        if (MsgSend(ctx->sup_coid, &reg, sizeof reg, &rep, sizeof rep) == -1) {
            perror("sentinel: register");
            name_close(ctx->sup_coid);
            ctx->sup_coid = -1;
        } else {
            ctx->workload_id = rep.workload_id;
            ctx->last_mode = rep.mode;
            ctx->role = rep.role;
        }
    } else {
        fprintf(stderr, "sentinel: supervisor not found, running '%s' standalone\n", ctx->name);
    }

    /* Arm the periodic timer: first release one period from now. */
    ctx->t0_ns = sentinel_now_ns() + ctx->period_ns;
    struct itimerspec its = {
        .it_value    = { .tv_sec = (time_t)(ctx->t0_ns / 1000000000ull),
                         .tv_nsec = (long)(ctx->t0_ns % 1000000000ull) },
        .it_interval = { .tv_sec = (time_t)(ctx->period_ns / 1000000000ull),
                         .tv_nsec = (long)(ctx->period_ns % 1000000000ull) },
    };
    /* QNX-specific: TIMER_PRECISE makes the timer expire at its exact time
     * instead of on the next clock tick (1 ms by default), which removes up
     * to a tick of release jitter. QNX 8.0 no longer allows shrinking the
     * tick with ClockPeriod(), so this is the way to get precise releases.
     * Fall back to a tick-based timer if the kernel refuses the flag. */
#ifdef TIMER_PRECISE
    if (timer_settime(ctx->timer_id, TIMER_ABSTIME | TIMER_PRECISE, &its, NULL) == 0)
        return 0;
    perror("sentinel: timer_settime(TIMER_PRECISE), falling back");
#endif
    if (timer_settime(ctx->timer_id, TIMER_ABSTIME, &its, NULL) == -1) {
        perror("sentinel: timer_settime");
        return -1;
    }
    return 0;
}

int sentinel_wait_period(sentinel_ctx_t *ctx)
{
    /* Overrun policy: SKIP. If a cycle overran (or the thread was starved),
     * the periodic timer has queued extra pulses. Running them back-to-back
     * would process stale data and build a backlog. Instead, the slot to run
     * is always derived from the clock, and a pulse for a slot that has
     * already run is discarded. Pulses may arrive up to a quarter period
     * "early" relative to the ideal release (timer tick quantization) and
     * still count for that slot. */
    struct _pulse pulse;
    const uint64_t slack = ctx->period_ns / 4;
    for (;;) {
        int rcvid = MsgReceive(ctx->chid, &pulse, sizeof pulse, NULL);
        if (rcvid == -1) {
            if (errno == EINTR) continue;
            perror("sentinel: MsgReceive");
            return -1;
        }
        if (rcvid != 0 || pulse.code != SENTINEL_PULSE_PERIOD)
            continue;

        uint64_t now = sentinel_now_ns();
        uint64_t slot = (now + slack > ctx->t0_ns)
                      ? (now + slack - ctx->t0_ns) / ctx->period_ns : 0;
        if (slot < ctx->seq)
            continue;                       /* stale pulse: slot already ran */
        if (slot > ctx->seq) {
            sentinel_trace(SENTINEL_TRACE_MISS, "%s overrun skipped=%llu", ctx->name,
                           (unsigned long long)(slot - ctx->seq));
        }
        ctx->seq = slot;
        ctx->t_release_ns = ctx->t0_ns + ctx->seq * ctx->period_ns;
        ctx->t_wake_ns = now;
        break;
    }
    sentinel_trace(SENTINEL_TRACE_RELEASE, "%s seq=%llu", ctx->name,
                   (unsigned long long)ctx->seq);
    return 0;
}

int sentinel_heartbeat(sentinel_ctx_t *ctx)
{
    uint64_t done = sentinel_now_ns();
    sentinel_trace(SENTINEL_TRACE_DONE, "%s seq=%llu rt_us=%llu", ctx->name,
                   (unsigned long long)ctx->seq,
                   (unsigned long long)((done - ctx->t_release_ns) / 1000));

    if (ctx->sup_coid != -1) {
        sentinel_heartbeat_msg_t hb = {
            .type         = SENTINEL_MSG_HEARTBEAT,
            .workload_id  = ctx->workload_id,
            .seq          = ctx->seq,
            .t_release_ns = ctx->t_release_ns,
            .t_wake_ns    = ctx->t_wake_ns,
            .t_done_ns    = done,
            .flags        = ctx->flags,
        };
        sentinel_reply_t rep;
        if (MsgSend(ctx->sup_coid, &hb, sizeof hb, &rep, sizeof rep) == -1) {
            /* Supervisor went away: keep running, assume the worst mode we saw. */
            perror("sentinel: heartbeat");
        } else {
            ctx->last_mode = rep.mode;
            /* Promotion arrives in the reply: new identity, role and the
             * priority/core of the slot being taken over. Adopt them now so
             * the very next cycle runs as the active instance. */
            if (rep.workload_id >= 0) ctx->workload_id = rep.workload_id;
            if (rep.role != ctx->role || (rep.prio > 0 && rep.prio != ctx->prio) ||
                (rep.runmask && rep.runmask != ctx->runmask)) {
                if (rep.prio > 0) ctx->prio = rep.prio;
                if (rep.runmask) ctx->runmask = rep.runmask;
                sentinel_apply_sched(ctx->prio, ctx->runmask);
                sentinel_trace(SENTINEL_TRACE_ROLLOUT, "%s role %d->%d prio=%d mask=0x%x",
                               ctx->name, ctx->role, rep.role, ctx->prio, ctx->runmask);
                ctx->role = rep.role;
            }
        }
    }
    ctx->seq++;
    return ctx->last_mode;
}

int sentinel_event(sentinel_ctx_t *ctx, const char *fmt, ...)
{
    if (ctx->sup_coid == -1 || ctx->workload_id < 0) return -1;
    sentinel_event_msg_t m = { .type = SENTINEL_MSG_EVENT, .workload_id = ctx->workload_id };
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m.text, sizeof m.text, fmt, ap);
    va_end(ap);
    return MsgSend(ctx->sup_coid, &m, sizeof m, NULL, 0) == -1 ? -1 : 0;
}

void sentinel_set_busy(sentinel_ctx_t *ctx, int busy)
{
    if (busy) ctx->flags |= SENTINEL_HB_BUSY;
    else      ctx->flags &= ~SENTINEL_HB_BUSY;
}

void sentinel_trace(int code, const char *fmt, ...)
{
    char buf[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    /* Silently does nothing if tracelogger is not running. */
    trace_logf(_NTO_TRACE_USERFIRST + code, "%s", buf);
}
