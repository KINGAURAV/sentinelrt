/*
 * sentinel-supervisor: the SentinelRT runtime supervisor for QNX 8.0.
 *
 * Responsibilities
 *   1. Launch every workload in the generated config with its scheduling
 *      parameters (priority, CPU runmask, period) passed via environment.
 *   2. Receive per-cycle heartbeats over QNX message passing and check each
 *      cycle's response time against its deadline.
 *   3. Detect stalls (no heartbeat for N periods) using a periodic timer pulse.
 *   4. Detect crashes (reaper thread -> pulse) and restart per policy.
 *   5. Compute the system mode (NOMINAL / DEGRADED / SAFE) and hand it back in
 *      every heartbeat reply, so the control loop switches to its fallback on
 *      its very next cycle.
 *   6. Run on-robot model rollouts (rollout.c) and serve /dev/sentinel
 *      (devctl.c) so a fleet agent can request swaps and read health.
 *   7. Write a JSON-lines event log that Deadline Doctor analyses on the host,
 *      and emit user events into the kernel trace for tracelogger.
 *
 * Usage: sentinel-supervisor /path/to/sentinel.conf
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/siginfo.h>
#include <sys/wait.h>

#include "supervisor.h"

extern char **environ;

sup_t S = {
    .prio = 60, .tick_ns = 1000000ull, .recover_ns = 2000000000ull,
    .log_path = "/tmp/sentinel/events.jsonl",
    .devctl_path = "/dev/sentinel",
    .log_mu = PTHREAD_MUTEX_INITIALIZER, .w_mu = PTHREAD_MUTEX_INITIALIZER,
    .status_mu = PTHREAD_MUTEX_INITIALIZER,
    .fc = { .enabled = false, .window_ms = 2000, .warn_ms = 3000, .min_slope_us_s = 500,
            .degrade = false },
    .ro = {
        .shadow_cycles = 150, .max_miss_rate = 0.02, .p99_budget_ns = 0 /* = deadline */,
        .watch_cycles = 300, .shadow_prio = 15, .idle_timeout_ns = 15000000000ull,
        .state = RO_IDLE, .base = -1, .cand = -1,
    },
};

const char *mode_str(sentinel_mode_t m)
{
    switch (m) {
    case SENTINEL_MODE_NOMINAL:  return "NOMINAL";
    case SENTINEL_MODE_DEGRADED: return "DEGRADED";
    case SENTINEL_MODE_SAFE:     return "SAFE";
    }
    return "?";
}

const char *crit_str(sentinel_crit_t c)
{
    switch (c) {
    case SENTINEL_CRIT_SAFETY:      return "safety";
    case SENTINEL_CRIT_MISSION:     return "mission";
    case SENTINEL_CRIT_BEST_EFFORT: return "best_effort";
    }
    return "?";
}

/* ------------------------------------------------------------------ log -- */

/* /tmp on the stock mkqnximage target is disk-backed (/data/var/tmp). The log
 * is fully buffered and flushed on mode changes, faults and rollout steps so
 * an incident is never lost. For production, move this behind a lock-free
 * ring + low-priority writer thread. */
void logf_json(const char *fmt, ...)
{
    if (!S.log) return;
    pthread_mutex_lock(&S.log_mu);
    fprintf(S.log, "{\"t\":%llu,", (unsigned long long)sentinel_now_ns());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(S.log, fmt, ap);
    va_end(ap);
    fputs("}\n", S.log);
    pthread_mutex_unlock(&S.log_mu);
}

void log_flush(void)
{
    if (!S.log) return;
    pthread_mutex_lock(&S.log_mu);
    fflush(S.log);
    pthread_mutex_unlock(&S.log_mu);
}

/* ---------------------------------------------------------------- stats -- */

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

/* p99 of the last `last_n` response times (all kept samples if last_n <= 0). */
uint32_t rt_p99_us(const workload_t *w, int last_n)
{
    int n = w->rt_n;
    if (last_n > 0 && last_n < n) n = last_n;
    if (n == 0) return 0;
    uint32_t tmp[RT_HIST];
    for (int i = 0; i < n; i++)
        tmp[i] = w->rt_hist[(w->rt_pos - 1 - i + RT_HIST) % RT_HIST];
    qsort(tmp, (size_t)n, sizeof tmp[0], cmp_u32);
    int k = (n * 99 + 99) / 100 - 1;
    return tmp[k < 0 ? 0 : k];
}

void reset_window(workload_t *w)
{
    memset(w->miss_ring, 0, sizeof w->miss_ring);
    w->miss_count = 0;
    w->miss_pos = 0;
    w->rt_n = 0;
    w->rt_pos = 0;
}

/* --------------------------------------------------------------- config -- */

static uint64_t parse_u64(const char *v) { return strtoull(v, NULL, 0); }

/* argv = cmd + comma-separated args (tokenized into w->argtok). */
void set_argv(workload_t *w, const char *args)
{
    snprintf(w->args, sizeof w->args, "%s", args ? args : "");
    snprintf(w->argtok, sizeof w->argtok, "%s", w->args);
    int n = 0;
    w->argv[n++] = w->cmd;
    char *save = NULL;
    for (char *a = strtok_r(w->argtok, ",", &save); a && n < MAX_ARGS;
         a = strtok_r(NULL, ",", &save))
        w->argv[n++] = a;
    w->argv[n] = NULL;
}

static int parse_workload_line(char *line, workload_t *w)
{
    memset(w, 0, sizeof *w);
    w->miss_window = 10;
    w->miss_threshold = 3;
    w->stall_periods = 3;
    w->max_restarts = 5;
    w->backoff_ns = 200000000ull;
    w->on_failure = FAIL_RESTART;
    w->crit = SENTINEL_CRIT_BEST_EFFORT;
    w->in_use = true;
    w->role = SENTINEL_ROLE_ACTIVE;
    w->shadow_of = -1;

    char args[ARGS_LEN] = "";
    char *save = NULL;
    for (char *tok = strtok_r(line, " \t\n", &save); tok; tok = strtok_r(NULL, " \t\n", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = tok, *v = eq + 1;
        if      (!strcmp(k, "name"))           snprintf(w->name, sizeof w->name, "%s", v);
        else if (!strcmp(k, "crit"))           w->crit = !strcmp(v, "safety") ? SENTINEL_CRIT_SAFETY
                                                       : !strcmp(v, "mission") ? SENTINEL_CRIT_MISSION
                                                       : SENTINEL_CRIT_BEST_EFFORT;
        else if (!strcmp(k, "prio"))           w->prio = atoi(v);
        else if (!strcmp(k, "runmask"))        w->runmask = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "period_us"))      w->period_ns = parse_u64(v) * 1000ull;
        else if (!strcmp(k, "deadline_us"))    w->deadline_ns = parse_u64(v) * 1000ull;
        else if (!strcmp(k, "cmd"))            snprintf(w->cmd, sizeof w->cmd, "%s", v);
        else if (!strcmp(k, "args"))           snprintf(args, sizeof args, "%s", v);
        else if (!strcmp(k, "version"))        snprintf(w->version, sizeof w->version, "%s", v);
        else if (!strcmp(k, "on_failure"))     w->on_failure = !strcmp(v, "ignore") ? FAIL_IGNORE
                                                             : !strcmp(v, "safe") ? FAIL_SAFE
                                                             : FAIL_RESTART;
        else if (!strcmp(k, "max_restarts"))   w->max_restarts = atoi(v);
        else if (!strcmp(k, "backoff_ms"))     w->backoff_ns = parse_u64(v) * 1000000ull;
        else if (!strcmp(k, "miss_window"))    w->miss_window = atoi(v);
        else if (!strcmp(k, "miss_threshold")) w->miss_threshold = atoi(v);
        else if (!strcmp(k, "stall_periods"))  w->stall_periods = atoi(v);
    }
    if (!w->name[0] || !w->cmd[0] || !w->period_ns) {
        fprintf(stderr, "supervisor: workload line missing name/cmd/period_us\n");
        return -1;
    }
    if (!w->deadline_ns) w->deadline_ns = w->period_ns;
    if (w->miss_window > MISS_WIN_MAX) w->miss_window = MISS_WIN_MAX;
    if (w->miss_window < 1) w->miss_window = 1;
    set_argv(w, args);
    return 0;
}

static int load_config(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return -1; }
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        char key[32];
        if (sscanf(line, "%31s", key) != 1) continue;
        char *rest = line + strlen(key);
        if (!strcmp(key, "workload")) {
            if (S.nw >= SENTINEL_MAX_WORKLOADS - 1) { fprintf(stderr, "too many workloads\n"); break; }
            if (parse_workload_line(rest, &S.w[S.nw]) == 0) S.nw++;
        } else if (!strcmp(key, "version")) {
            ro_parse_version(rest);
        } else if (!strcmp(key, "rollout")) {
            ro_parse_policy(rest);
        } else if (!strcmp(key, "forecast")) {
            fc_parse(rest);
        } else if (!strcmp(key, "supervisor_prio")) {
            S.prio = atoi(rest);
        } else if (!strcmp(key, "supervisor_runmask")) {
            S.runmask = (uint32_t)strtoul(rest, NULL, 0);
        } else if (!strcmp(key, "tick_us")) {
            S.tick_ns = parse_u64(rest) * 1000ull;
        } else if (!strcmp(key, "clock_period_us")) {
            S.clock_period_ns = parse_u64(rest) * 1000ull;
        } else if (!strcmp(key, "recover_ms")) {
            S.recover_ns = parse_u64(rest) * 1000000ull;
        } else if (!strcmp(key, "log")) {
            sscanf(rest, "%255s", S.log_path);
        } else if (!strcmp(key, "devctl")) {
            sscanf(rest, "%63s", S.devctl_path);
            if (!strcmp(S.devctl_path, "none")) S.devctl_path[0] = '\0';
        }
    }
    fclose(f);
    return S.nw > 0 ? 0 : -1;
}

/* ---------------------------------------------------------------- spawn -- */

int spawn_workload(int idx)
{
    workload_t *w = &S.w[idx];

    /* Environment = inherited env + SENTINEL_* scheduling variables. */
    int nenv = 0;
    while (environ[nenv]) nenv++;
    char **envp = calloc((size_t)nenv + 6, sizeof *envp);
    if (!envp) return -1;
    for (int i = 0; i < nenv; i++) envp[i] = environ[i];
    char e1[64], e2[32], e3[32], e4[48], e5[32];
    snprintf(e1, sizeof e1, "SENTINEL_WORKLOAD=%s", w->name);
    snprintf(e2, sizeof e2, "SENTINEL_PRIO=%d", w->prio);
    snprintf(e3, sizeof e3, "SENTINEL_RUNMASK=0x%x", w->runmask);
    snprintf(e4, sizeof e4, "SENTINEL_PERIOD_US=%llu", (unsigned long long)(w->period_ns / 1000));
    snprintf(e5, sizeof e5, "SENTINEL_ROLE=%s", w->role == SENTINEL_ROLE_SHADOW ? "shadow" : "active");
    envp[nenv++] = e1; envp[nenv++] = e2; envp[nenv++] = e3; envp[nenv++] = e4; envp[nenv++] = e5;
    envp[nenv] = NULL;

    /* The supervisor blocks termination signals (they are handled by a
     * sigwait thread); children must start with a clean signal mask. */
    posix_spawnattr_t attr;
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_init(&attr);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK);

    pid_t pid;
    int rc = posix_spawn(&pid, w->cmd, NULL, &attr, w->argv, envp);
    posix_spawnattr_destroy(&attr);
    free(envp);
    if (rc != 0) {
        fprintf(stderr, "supervisor: spawn %s: %s\n", w->cmd, strerror(rc));
        logf_json("\"ev\":\"spawn_failed\",\"w\":\"%s\",\"err\":%d", w->name, rc);
        return -1;
    }

    pthread_mutex_lock(&S.w_mu);
    w->pid = pid;
    w->alive = true;
    w->registered = false;
    w->stalled = false;
    w->last_hb_ns = sentinel_now_ns();   /* grace: count stall from spawn */
    w->restart_at_ns = 0;
    pthread_mutex_unlock(&S.w_mu);

    logf_json("\"ev\":\"spawn\",\"w\":\"%s\",\"pid\":%d,\"v\":\"%s\",\"role\":\"%s\"", w->name, (int)pid,
              w->version, w->role == SENTINEL_ROLE_SHADOW ? "shadow" : "active");
    printf("supervisor: started %-16s pid=%d prio=%d runmask=0x%x%s%s\n",
           w->name, (int)pid, w->prio, w->runmask, w->version[0] ? " version=" : "", w->version);
    return 0;
}

/* Reaper thread: blocks in waitpid() and turns each exit into a pulse for
 * the main loop, so all state changes happen on one thread. */
static void *reaper(void *arg)
{
    (void)arg;
    for (;;) {
        int status;
        pid_t pid = waitpid(-1, &status, 0);
        if (pid == -1) {
            if (errno == ECHILD) { usleep(100000); continue; }
            if (errno == EINTR) continue;
            perror("supervisor: waitpid");
            continue;
        }
        int idx = -1;
        pthread_mutex_lock(&S.w_mu);
        for (int i = 0; i < S.nw; i++)
            if (S.w[i].in_use && S.w[i].pid == pid) {
                idx = i; S.w[i].alive = false; S.w[i].registered = false; break;
            }
        pthread_mutex_unlock(&S.w_mu);
        if (idx < 0) continue;      /* e.g. a process replaced by a swap */

        if (WIFSIGNALED(status))
            logf_json("\"ev\":\"exit\",\"w\":\"%s\",\"pid\":%d,\"signal\":%d",
                      S.w[idx].name, (int)pid, WTERMSIG(status));
        else
            logf_json("\"ev\":\"exit\",\"w\":\"%s\",\"pid\":%d,\"code\":%d",
                      S.w[idx].name, (int)pid, WEXITSTATUS(status));
        log_flush();
        MsgSendPulse(S.self_coid, S.prio, SENTINEL_PULSE_CHILD, idx);
    }
    return NULL;
}

/* ----------------------------------------------------------------- mode -- */

bool workload_unhealthy(const workload_t *w)
{
    return !w->alive || w->stalled || w->miss_count >= w->miss_threshold ||
           (S.fc.degrade && w->fc_warned && w->crit == SENTINEL_CRIT_MISSION);
}

void evaluate_mode(uint64_t now)
{
    sentinel_mode_t want = SENTINEL_MODE_NOMINAL;
    char cause[160] = "all workloads healthy";

    for (int i = 0; i < S.nw; i++) {
        workload_t *w = &S.w[i];
        if (!w->in_use || w->role == SENTINEL_ROLE_SHADOW) continue;  /* shadows never affect mode */
        bool bad = workload_unhealthy(w);
        if (bad) w->last_unhealthy_ns = now;
        bool recovering = w->last_unhealthy_ns && (now - w->last_unhealthy_ns) < S.recover_ns;
        if (!bad && !recovering) continue;

        sentinel_mode_t m = SENTINEL_MODE_NOMINAL;
        if (w->crit == SENTINEL_CRIT_SAFETY)                         m = SENTINEL_MODE_SAFE;
        else if (w->crit == SENTINEL_CRIT_MISSION)                   m = SENTINEL_MODE_DEGRADED;
        if (bad && w->on_failure == FAIL_SAFE && !w->alive)          m = SENTINEL_MODE_SAFE;

        if (m > want) {
            want = m;
            if (!w->alive)        snprintf(cause, sizeof cause, "%s: process down", w->name);
            else if (w->stalled)  snprintf(cause, sizeof cause, "%s: no heartbeat for %d periods",
                                           w->name, w->stall_periods);
            else if (bad && w->miss_count < w->miss_threshold && w->fc_warned)
                                  snprintf(cause, sizeof cause, "%s: forecast: deadline breach in %.1f s",
                                           w->name, w->fc_ttb_ms / 1000.0);
            else if (bad)         snprintf(cause, sizeof cause, "%s: %d/%d deadline misses",
                                           w->name, w->miss_count, w->miss_window);
            else                  snprintf(cause, sizeof cause, "%s: recovering (hysteresis)", w->name);
        }
    }

    if (want != S.mode) {
        logf_json("\"ev\":\"mode\",\"from\":\"%s\",\"to\":\"%s\",\"cause\":\"%s\"",
                  mode_str(S.mode), mode_str(want), cause);
        sentinel_trace(SENTINEL_TRACE_MODE, "%s->%s %s", mode_str(S.mode), mode_str(want), cause);
        printf("supervisor: MODE %s -> %s (%s)\n", mode_str(S.mode), mode_str(want), cause);
        log_flush();
        S.mode = want;
        snprintf(S.mode_cause, sizeof S.mode_cause, "%s", cause);
    }
}

/* ------------------------------------------------------------- handlers -- */

static void on_heartbeat(const sentinel_heartbeat_msg_t *hb, sentinel_reply_t *rep)
{
    if (hb->workload_id < 0 || hb->workload_id >= S.nw || !S.w[hb->workload_id].in_use) return;
    int idx = hb->workload_id;
    workload_t *w = &S.w[idx];
    uint64_t now = sentinel_now_ns();

    /* Guard against a client reporting done < release (clock misuse or a
     * client bug): count it as zero response instead of a huge unsigned value. */
    uint64_t rt = hb->t_done_ns > hb->t_release_ns ? hb->t_done_ns - hb->t_release_ns : 0;
    bool miss = rt > w->deadline_ns;

    /* Sliding window of the last N cycles. */
    w->miss_count -= w->miss_ring[w->miss_pos];
    w->miss_ring[w->miss_pos] = miss ? 1 : 0;
    w->miss_count += w->miss_ring[w->miss_pos];
    w->miss_pos = (w->miss_pos + 1) % w->miss_window;

    w->cycles++;
    w->misses += miss;
    w->last_rt_us = (uint32_t)(rt / 1000);
    w->rt_hist[w->rt_pos] = w->last_rt_us;
    w->rt_pos = (w->rt_pos + 1) % RT_HIST;
    if (w->rt_n < RT_HIST) w->rt_n++;
    w->busy = (hb->flags & SENTINEL_HB_BUSY) != 0;

    w->last_hb_ns = now;
    if (w->stalled) {
        w->stalled = false;
        logf_json("\"ev\":\"unstall\",\"w\":\"%s\"", w->name);
    }

    logf_json("\"ev\":\"hb\",\"w\":\"%s\",\"seq\":%llu,\"rel\":%llu,\"wake\":%llu,\"done\":%llu,\"miss\":%d%s",
              w->name, (unsigned long long)hb->seq, (unsigned long long)hb->t_release_ns,
              (unsigned long long)hb->t_wake_ns, (unsigned long long)hb->t_done_ns, miss ? 1 : 0,
              w->busy ? ",\"busy\":1" : "");
    if (miss)
        sentinel_trace(SENTINEL_TRACE_MISS, "%s seq=%llu rt_us=%llu dl_us=%llu", w->name,
                       (unsigned long long)hb->seq, (unsigned long long)(rt / 1000),
                       (unsigned long long)(w->deadline_ns / 1000));

    rep->workload_id = idx;
    rep->role = w->role;
    rep->prio = w->prio;
    rep->runmask = w->runmask;
    ro_on_heartbeat(idx, rep);       /* may promote: changes id/role/prio/mask */
    evaluate_mode(now);
    rep->mode = S.mode;              /* mode AFTER accounting for this heartbeat */
}

static int on_register(const sentinel_register_msg_t *reg, sentinel_reply_t *rep)
{
    for (int i = 0; i < S.nw; i++) {
        workload_t *w = &S.w[i];
        if (w->in_use && strncmp(w->name, reg->name, SENTINEL_NAME_LEN) == 0) {
            w->registered = true;
            w->last_hb_ns = sentinel_now_ns();
            memset(w->miss_ring, 0, sizeof w->miss_ring);
            w->miss_count = 0;
            logf_json("\"ev\":\"register\",\"w\":\"%s\",\"pid\":%d", w->name, reg->pid);
            rep->role = w->role;
            rep->prio = w->prio;
            rep->runmask = w->runmask;
            return i;
        }
    }
    logf_json("\"ev\":\"register_unknown\",\"name\":\"%.31s\"", reg->name);
    return -1;
}

static void on_tick(void)
{
    static unsigned ticks;
    ticks++;
    uint64_t now = sentinel_now_ns();
    for (int i = 0; i < S.nw; i++) {
        workload_t *w = &S.w[i];
        if (!w->in_use) continue;

        if (w->alive && !w->stalled &&
            now - w->last_hb_ns > (uint64_t)w->stall_periods * w->period_ns) {
            w->stalled = true;
            logf_json("\"ev\":\"stall\",\"w\":\"%s\",\"since_ms\":%llu", w->name,
                      (unsigned long long)((now - w->last_hb_ns) / 1000000));
            sentinel_trace(SENTINEL_TRACE_MISS, "%s STALL", w->name);
        }
        if (!w->alive && w->restart_at_ns && now >= w->restart_at_ns) {
            w->restarts++;
            logf_json("\"ev\":\"restart\",\"w\":\"%s\",\"n\":%d", w->name, w->restarts);
            sentinel_trace(SENTINEL_TRACE_RESTART, "%s n=%d", w->name, w->restarts);
            if (spawn_workload(i) != 0) w->restart_at_ns = now + w->backoff_ns;
        }
    }
    ro_on_tick(now);
    if (ticks % 100 == 0)                          /* forecast every 100 ms */
        for (int i = 0; i < S.nw; i++) fc_update(&S.w[i], now);
    evaluate_mode(now);
    if (ticks % 50 == 0) status_refresh();       /* /dev/sentinel snapshot */
    if (ticks % 500 == 0) log_flush();           /* keep the log tail fresh for consoles */
}

static volatile bool g_stopping = false;
static struct _clockperiod g_old_clock;     /* restored on shutdown */
static bool g_clock_changed = false;

/* Signal thread: termination signals are blocked in every thread and
 * collected here with sigwait(), then forwarded to the main loop as a pulse. */
static void *signal_thread(void *arg)
{
    sigset_t *set = arg;
    int sig;
    while (sigwait(set, &sig) != 0) { }
    MsgSendPulse(S.self_coid, S.prio, SENTINEL_PULSE_SHUTDOWN, sig);
    return NULL;
}

static void shutdown_all(int sig)
{
    g_stopping = true;
    logf_json("\"ev\":\"shutdown\",\"signal\":%d", sig);
    printf("supervisor: signal %d, stopping workloads\n", sig);
    pthread_mutex_lock(&S.w_mu);
    for (int i = 0; i < S.nw; i++)
        if (S.w[i].in_use && S.w[i].alive) kill(S.w[i].pid, SIGTERM);
    pthread_mutex_unlock(&S.w_mu);
    usleep(100000);         /* let the reaper log the exits */
    if (g_clock_changed) ClockPeriod(CLOCK_REALTIME, &g_old_clock, NULL, 0);
    log_flush();
    if (S.log) fclose(S.log);
    exit(0);
}

static void on_child_exit(int idx)
{
    if (idx < 0 || idx >= S.nw || g_stopping || !S.w[idx].in_use) return;
    workload_t *w = &S.w[idx];
    if (w->role == SENTINEL_ROLE_SHADOW) {   /* a candidate died: rollout decides */
        ro_on_exit(idx);
        return;
    }
    ro_on_exit(idx);                          /* may roll back a fresh promotion */
    if (!w->alive && w->on_failure == FAIL_RESTART && w->restarts < w->max_restarts) {
        /* Exponential backoff: backoff * 2^restarts, capped at 5 s. */
        uint64_t delay = w->backoff_ns << (w->restarts < 5 ? w->restarts : 5);
        if (delay > 5000000000ull) delay = 5000000000ull;
        w->restart_at_ns = sentinel_now_ns() + delay;
    } else if (!w->alive) {
        w->restart_at_ns = 0;
        logf_json("\"ev\":\"gave_up\",\"w\":\"%s\",\"restarts\":%d", w->name, w->restarts);
    }
    evaluate_mode(sentinel_now_ns());
}

/* ----------------------------------------------------------------- main -- */

typedef union {
    uint16_t                 type;
    struct _pulse            pulse;
    sentinel_register_msg_t  reg;
    sentinel_heartbeat_msg_t hb;
    sentinel_event_msg_t     evm;
} sup_msg_t;

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s sentinel.conf\n", argv[0]);
        return 2;
    }
    if (load_config(argv[1]) != 0) {
        fprintf(stderr, "supervisor: no valid workloads in %s\n", argv[1]);
        return 1;
    }
    S.t_start_ns = sentinel_now_ns();
    if (sentinel_apply_sched(S.prio, S.runmask) != 0)
        fprintf(stderr, "supervisor: warning: could not apply priority %d (run as root?)\n", S.prio);

    S.log = fopen(S.log_path, "w");
    if (!S.log) perror(S.log_path);
    else setvbuf(S.log, NULL, _IOFBF, 1 << 16);

    /* Emit config so the analyzer knows every deadline and criticality. */
    for (int i = 0; i < S.nw; i++) {
        workload_t *w = &S.w[i];
        logf_json("\"ev\":\"config\",\"w\":\"%s\",\"crit\":\"%s\",\"prio\":%d,\"runmask\":%u,"
                  "\"period_us\":%llu,\"deadline_us\":%llu,\"v\":\"%s\"",
                  w->name, crit_str(w->crit), w->prio, w->runmask,
                  (unsigned long long)(w->period_ns / 1000),
                  (unsigned long long)(w->deadline_ns / 1000), w->version);
    }

    /* Optional: shrink the system tick. QNX 8.0 returns "Not supported";
     * libsentinel uses TIMER_PRECISE timers instead. Kept for older kernels. */
    if (S.clock_period_ns) {
        struct _clockperiod cp = { .nsec = (uint32_t)S.clock_period_ns, .fract = 0 };
        if (ClockPeriod(CLOCK_REALTIME, &cp, &g_old_clock, 0) == -1) {
            perror("supervisor: ClockPeriod");
        } else {
            g_clock_changed = true;
            logf_json("\"ev\":\"clock_period\",\"old_ns\":%u,\"new_ns\":%u", g_old_clock.nsec, cp.nsec);
        }
    }

    S.attach = name_attach(NULL, SENTINEL_NAME, 0);
    if (!S.attach) { perror("supervisor: name_attach"); return 1; }
    S.self_coid = ConnectAttach(0, 0, S.attach->chid, _NTO_SIDE_CHANNEL, 0);
    if (S.self_coid == -1) { perror("supervisor: ConnectAttach"); return 1; }

    /* Watchdog tick: periodic timer delivering a pulse at supervisor priority. */
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, S.self_coid, S.prio, SENTINEL_PULSE_TICK, 0);
    timer_t tick;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tick) == -1) { perror("timer_create"); return 1; }
    struct itimerspec its = {
        .it_value    = { .tv_sec = 0, .tv_nsec = (long)S.tick_ns },
        .it_interval = { .tv_sec = (time_t)(S.tick_ns / 1000000000ull),
                         .tv_nsec = (long)(S.tick_ns % 1000000000ull) },
    };
    timer_settime(tick, 0, &its, NULL);

    /* Block termination signals in all threads (inherited by threads created
     * below) and handle them on a dedicated sigwait thread. */
    static sigset_t term;
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    sigaddset(&term, SIGINT);
    sigaddset(&term, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &term, NULL);
    pthread_t st, rt;
    pthread_create(&st, NULL, signal_thread, &term);
    pthread_create(&rt, NULL, reaper, NULL);

    status_refresh();
    if (S.devctl_path[0] && devctl_start(S.devctl_path) != 0)
        fprintf(stderr, "supervisor: warning: %s not available\n", S.devctl_path);

    ro_verify_active();
    for (int i = 0; i < S.nw; i++) spawn_workload(i);
    logf_json("\"ev\":\"mode\",\"from\":\"NOMINAL\",\"to\":\"NOMINAL\",\"cause\":\"startup\"");

    sup_msg_t msg;
    for (;;) {
        int rcvid = MsgReceive(S.attach->chid, &msg, sizeof msg, NULL);
        if (rcvid == -1) {
            if (errno == EINTR) continue;
            perror("supervisor: MsgReceive");
            continue;
        }

        if (rcvid == 0) {   /* pulse */
            switch (msg.pulse.code) {
            case SENTINEL_PULSE_TICK:     on_tick(); break;
            case SENTINEL_PULSE_CHILD:    on_child_exit(msg.pulse.value.sival_int); break;
            case SENTINEL_PULSE_CMD:      devctl_handle_commands(); break;
            case SENTINEL_PULSE_SHUTDOWN: shutdown_all(msg.pulse.value.sival_int); break;
            case _PULSE_CODE_DISCONNECT:  ConnectDetach(msg.pulse.scoid); break;
            default: break;
            }
            continue;
        }

        /* name_open() sends an _IO_CONNECT; accept it. Reject other resmgr msgs. */
        if (msg.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
        if (msg.type > _IO_BASE && msg.type <= _IO_MAX) { MsgError(rcvid, ENOSYS); continue; }

        sentinel_reply_t rep = { .workload_id = -1, .mode = S.mode, .role = SENTINEL_ROLE_ACTIVE };
        switch (msg.type) {
        case SENTINEL_MSG_REGISTER:
            rep.workload_id = on_register(&msg.reg, &rep);
            rep.mode = S.mode;
            MsgReply(rcvid, EOK, &rep, sizeof rep);
            break;
        case SENTINEL_MSG_HEARTBEAT:
            on_heartbeat(&msg.hb, &rep);
            MsgReply(rcvid, EOK, &rep, sizeof rep);
            break;
        case SENTINEL_MSG_EVENT: {
            int id = msg.evm.workload_id;
            msg.evm.text[sizeof msg.evm.text - 1] = '\0';
            for (char *c = msg.evm.text; *c; c++) if (*c == '\n' || *c == '\r') *c = ' ';
            if (id >= 0 && id < S.nw && S.w[id].in_use && msg.evm.text[0])
                logf_json("\"ev\":\"wl\",\"w\":\"%s\",%s", S.w[id].name, msg.evm.text);
            MsgReply(rcvid, EOK, NULL, 0);
            break;
        }
        default:
            MsgError(rcvid, ENOSYS);
            break;
        }
    }
}
