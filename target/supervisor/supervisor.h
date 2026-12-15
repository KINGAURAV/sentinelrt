/*
 * Shared state of sentinel-supervisor, split across:
 *   supervisor.c  config, spawning, heartbeats, stall/crash handling, modes
 *   rollout.c     on-robot model rollouts: shadow -> safe point -> promote
 *                 -> watch -> commit | rollback
 *   devctl.c      /dev/sentinel resource manager (status + control)
 *
 * Threads: main (MsgReceive loop, owns all state), reaper (waitpid), signal
 * (sigwait), devctl (resource manager). Only the main thread mutates
 * workload/rollout state; other threads talk to it with pulses. w_mu guards
 * pid/alive/in_use against the reaper; status_mu guards the status snapshot.
 */
#ifndef SENTINEL_SUPERVISOR_H
#define SENTINEL_SUPERVISOR_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/dispatch.h>
#include <sys/types.h>

#include "../common/protocol.h"
#include "../common/sentinel.h"

#define MAX_ARGS        16
#define MISS_WIN_MAX    64
#define RT_HIST         512      /* response-time samples kept for p99 */
#define MAX_VERSIONS    16
#define VERSION_LEN     16
#define ARGS_LEN        192

typedef enum { FAIL_RESTART, FAIL_IGNORE, FAIL_SAFE } fail_policy_t;

typedef struct {
    /* --- from config --- */
    char            name[SENTINEL_NAME_LEN];
    sentinel_crit_t crit;
    int             prio;
    uint32_t        runmask;
    uint64_t        period_ns;
    uint64_t        deadline_ns;
    char            cmd[256];
    char            args[ARGS_LEN];      /* comma-separated, as in the config */
    char            argtok[ARGS_LEN];    /* tokenized copy argv points into   */
    char           *argv[MAX_ARGS + 2];
    fail_policy_t   on_failure;
    int             max_restarts;
    uint64_t        backoff_ns;
    int             miss_window;
    int             miss_threshold;
    int             stall_periods;
    char            version[VERSION_LEN];  /* active model version ("" = n/a) */

    /* --- rollout --- */
    bool            in_use;              /* slot holds a workload            */
    int             role;                /* sentinel_role_t                  */
    int             shadow_of;           /* base slot index, or -1           */

    /* --- runtime state --- */
    pid_t           pid;
    bool            alive;
    bool            registered;
    int             restarts;
    uint64_t        restart_at_ns;       /* 0 = no restart pending */
    uint64_t        last_hb_ns;
    bool            stalled;
    bool            busy;                /* last heartbeat said mid-task      */
    uint8_t         miss_ring[MISS_WIN_MAX];
    int             miss_pos;
    int             miss_count;
    uint64_t        last_unhealthy_ns;
    uint64_t        cycles;
    uint64_t        misses;
    uint32_t        last_rt_us;
    uint32_t        rt_hist[RT_HIST];    /* ring of recent response times    */
    int             rt_pos;
    int             rt_n;

    /* --- deadline forecast --- */
    bool            fc_warned;           /* breach predicted within warn window */
    int32_t         fc_slope_us_s;       /* response-time trend, us per second  */
    int32_t         fc_headroom_us;      /* deadline - recent response level    */
    int32_t         fc_ttb_ms;           /* predicted time to breach, -1 = none */
    uint64_t        fc_warn_t_ns;
} workload_t;

typedef struct {
    bool     enabled;
    uint32_t window_ms;      /* regression window                         */
    uint32_t warn_ms;        /* warn when breach predicted within this    */
    int32_t  min_slope_us_s; /* ignore trends flatter than this           */
    bool     degrade;        /* act: treat a predicted breach as unhealthy */
} forecast_cfg_t;

typedef struct {
    char workload[SENTINEL_NAME_LEN];
    char id[VERSION_LEN];
    char args[ARGS_LEN];
    char model[128];       /* model file on the robot ("" = none)          */
    char sha256[65];       /* digest pinned at build time by sentinelc     */
} version_t;

typedef enum { RO_IDLE, RO_SHADOW, RO_WAIT_SAFE, RO_PROMOTE, RO_WATCH } ro_state_t;

typedef struct {
    /* policy (from config) */
    int        shadow_cycles;        /* cycles a candidate must run in shadow  */
    double     max_miss_rate;        /* shadow verdict: miss rate limit        */
    uint64_t   p99_budget_ns;        /* shadow verdict: p99 response limit     */
    int        watch_cycles;         /* cycles watched after promotion         */
    char       safe_point[SENTINEL_NAME_LEN];  /* workload whose BUSY gates swaps */
    uint32_t   shadow_runmask;
    int        shadow_prio;
    uint64_t   idle_timeout_ns;      /* give up waiting for a safe point       */

    /* state */
    ro_state_t state;
    int        base;                 /* slot being upgraded                    */
    int        cand;                 /* shadow slot                            */
    char       from[VERSION_LEN], to[VERSION_LEN];
    char       from_args[ARGS_LEN];
    uint64_t   t_state_ns;
    uint64_t   watch_start_cycles;
    char       last_verdict[192];
    int        n_commit, n_reject, n_rollback;
} rollout_t;

typedef struct {
    workload_t      w[SENTINEL_MAX_WORKLOADS];
    int             nw;                  /* slots used (in_use may be false)  */
    version_t       versions[MAX_VERSIONS];
    int             nversions;
    rollout_t       ro;
    forecast_cfg_t  fc;
    int             prio;
    uint32_t        runmask;
    uint64_t        tick_ns;
    uint64_t        recover_ns;
    uint64_t        clock_period_ns;
    char            log_path[256];
    char            devctl_path[64];     /* "" = no resource manager */
    uint64_t        t_start_ns;

    FILE           *log;
    pthread_mutex_t log_mu;
    pthread_mutex_t w_mu;
    pthread_mutex_t status_mu;
    char            status[4096];        /* JSON snapshot for /dev/sentinel  */
    size_t          status_len;

    name_attach_t  *attach;
    int             self_coid;
    sentinel_mode_t mode;
    char            mode_cause[160];
} sup_t;

extern sup_t S;

/* supervisor.c */
void        logf_json(const char *fmt, ...);
void        log_flush(void);
int         spawn_workload(int idx);
void        set_argv(workload_t *w, const char *args);
bool        workload_unhealthy(const workload_t *w);
void        evaluate_mode(uint64_t now);
const char *mode_str(sentinel_mode_t m);
const char *crit_str(sentinel_crit_t c);
uint32_t    rt_p99_us(const workload_t *w, int last_n);
void        reset_window(workload_t *w);

/* forecast.c */
void fc_parse(char *line);
void fc_update(workload_t *w, uint64_t now);

/* rollout.c */
void ro_parse_policy(char *line);
int  ro_parse_version(char *line);
int  ro_request(const char *workload, const char *version, char *why, size_t whylen);
int  ro_manual_rollback(const char *workload, char *why, size_t whylen);
void ro_abort(const char *reason);
void ro_on_heartbeat(int idx, sentinel_reply_t *rep);
void ro_on_tick(uint64_t now);
void ro_on_exit(int idx);
int  ro_status_json(char *buf, size_t len);
void ro_verify_active(void);

/* devctl.c */
int  devctl_start(const char *path);
void devctl_handle_commands(void);
void status_refresh(void);

#endif /* SENTINEL_SUPERVISOR_H */
