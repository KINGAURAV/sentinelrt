/*
 * On-robot model rollouts, judged on real-time evidence.
 *
 * A fleet manager decides WHICH robots get a new model version.
 * This decides, on the robot itself, WHETHER the new version may drive it:
 *
 *   IDLE -> SHADOW     candidate runs as a separate process on a spare core at
 *                      low priority, does the real work, publishes nothing;
 *                      the supervisor times every cycle against the budgets
 *        -> WAIT_SAFE  shadow passed; wait until the safe-point workload (the
 *                      control loop) reports it is not mid-task
 *        -> PROMOTE    executed inside the candidate's next heartbeat: the
 *                      reply hands it the active slot's identity, priority and
 *                      core; the old process is stopped
 *        -> WATCH      deadline misses, a stall or a crash within the watch
 *                      window roll back to the previous version; otherwise
 *                      the rollout is committed
 *
 * Shadow candidates never affect the system mode, so a bad model is rejected
 * without the robot ever acting on it.
 */
#include <signal.h>
#include <stdlib.h>
#include <string.h>

#include "../common/sha256.h"
#include "supervisor.h"

#define R (S.ro)

static const char *ro_state_str(ro_state_t s)
{
    switch (s) {
    case RO_IDLE:      return "IDLE";
    case RO_SHADOW:    return "SHADOW";
    case RO_WAIT_SAFE: return "WAIT_SAFE_POINT";
    case RO_PROMOTE:   return "PROMOTING";
    case RO_WATCH:     return "WATCH";
    }
    return "?";
}

/* ------------------------------------------------------------- config -- */

void ro_parse_policy(char *line)
{
    char *save = NULL;
    for (char *tok = strtok_r(line, " \t\n", &save); tok; tok = strtok_r(NULL, " \t\n", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = tok, *v = eq + 1;
        if      (!strcmp(k, "shadow_cycles"))   R.shadow_cycles = atoi(v);
        else if (!strcmp(k, "max_miss_rate"))   R.max_miss_rate = atof(v);
        else if (!strcmp(k, "p99_budget_us"))   R.p99_budget_ns = strtoull(v, NULL, 0) * 1000ull;
        else if (!strcmp(k, "watch_cycles"))    R.watch_cycles = atoi(v);
        else if (!strcmp(k, "safe_point"))      snprintf(R.safe_point, sizeof R.safe_point, "%s", v);
        else if (!strcmp(k, "shadow_runmask"))  R.shadow_runmask = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "shadow_prio"))     R.shadow_prio = atoi(v);
        else if (!strcmp(k, "idle_timeout_ms")) R.idle_timeout_ns = strtoull(v, NULL, 0) * 1000000ull;
    }
}

int ro_parse_version(char *line)
{
    if (S.nversions >= MAX_VERSIONS) return -1;
    version_t *v = &S.versions[S.nversions];
    memset(v, 0, sizeof *v);
    char *save = NULL;
    for (char *tok = strtok_r(line, " \t\n", &save); tok; tok = strtok_r(NULL, " \t\n", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = '\0';
        if      (!strcmp(tok, "workload")) snprintf(v->workload, sizeof v->workload, "%s", eq + 1);
        else if (!strcmp(tok, "id"))       snprintf(v->id, sizeof v->id, "%s", eq + 1);
        else if (!strcmp(tok, "args"))     snprintf(v->args, sizeof v->args, "%s", eq + 1);
        else if (!strcmp(tok, "model"))    snprintf(v->model, sizeof v->model, "%s", eq + 1);
        else if (!strcmp(tok, "sha256"))   snprintf(v->sha256, sizeof v->sha256, "%s", eq + 1);
    }
    if (!v->workload[0] || !v->id[0]) return -1;
    S.nversions++;
    return 0;
}

static const version_t *find_version(const char *workload, const char *id)
{
    for (int i = 0; i < S.nversions; i++)
        if (!strcmp(S.versions[i].workload, workload) && !strcmp(S.versions[i].id, id))
            return &S.versions[i];
    return NULL;
}

static int find_active(const char *name)
{
    for (int i = 0; i < S.nw; i++)
        if (S.w[i].in_use && S.w[i].role == SENTINEL_ROLE_ACTIVE && !strcmp(S.w[i].name, name))
            return i;
    return -1;
}

static int find_idx(const char *name)
{
    for (int i = 0; i < S.nw; i++)
        if (S.w[i].in_use && !strcmp(S.w[i].name, name)) return i;
    return -1;
}

static void set_state(ro_state_t st)
{
    R.state = st;
    R.t_state_ns = sentinel_now_ns();
    sentinel_trace(SENTINEL_TRACE_ROLLOUT, "rollout %s %s->%s", ro_state_str(st), R.from, R.to);
}

/* ------------------------------------------------------------ helpers -- */

static uint64_t budget_ns(const workload_t *base)
{
    return R.p99_budget_ns ? R.p99_budget_ns : base->deadline_ns;
}

/* Stop the candidate process and release its slot. */
static void drop_candidate(void)
{
    if (R.cand < 0) return;
    workload_t *c = &S.w[R.cand];
    pthread_mutex_lock(&S.w_mu);
    pid_t pid = c->alive ? c->pid : 0;
    c->in_use = false;               /* reaper ignores it from now on */
    c->alive = false;
    pthread_mutex_unlock(&S.w_mu);
    if (pid > 0) kill(pid, SIGTERM);
    R.cand = -1;
}

static void finish(const char *ev, const char *reason)
{
    workload_t *b = &S.w[R.base];
    snprintf(R.last_verdict, sizeof R.last_verdict, "%s %s->%s: %s", ev, R.from, R.to, reason);
    logf_json("\"ev\":\"%s\",\"w\":\"%s\",\"from\":\"%s\",\"to\":\"%s\",\"reason\":\"%s\","
              "\"active\":\"%s\"", ev, b->name, R.from, R.to, reason, b->version);
    printf("supervisor: ROLLOUT %s %s %s->%s (%s), active=%s\n", ev, b->name, R.from, R.to, reason,
           b->version);
    log_flush();
    set_state(RO_IDLE);
    status_refresh();
}

static void reject(const char *reason)
{
    drop_candidate();
    R.n_reject++;
    finish("rollout_reject", reason);
}

void ro_abort(const char *reason)
{
    if (R.state == RO_IDLE) return;
    if (R.state == RO_WATCH) return;  /* already promoted: use rollback */
    drop_candidate();
    finish("rollout_abort", reason);
}

static void rollback(const char *reason)
{
    workload_t *b = &S.w[R.base];
    pthread_mutex_lock(&S.w_mu);
    pid_t bad = b->alive ? b->pid : 0;
    pthread_mutex_unlock(&S.w_mu);

    /* Restore the previous version and start it BEFORE stopping the bad one,
     * so b->pid already points at the new process when the reaper sees the
     * old one exit (it is then ignored instead of triggering a restart). */
    snprintf(b->version, sizeof b->version, "%s", R.from);
    set_argv(b, R.from_args);
    b->role = SENTINEL_ROLE_ACTIVE;
    reset_window(b);
    b->restarts = 0;
    spawn_workload(R.base);
    if (bad > 0) kill(bad, SIGTERM);
    R.n_rollback++;
    sentinel_trace(SENTINEL_TRACE_ROLLOUT, "ROLLBACK %s %s->%s %s", b->name, R.to, R.from, reason);
    finish("rollback", reason);
}

static void commit(void)
{
    R.n_commit++;
    char why[96];
    snprintf(why, sizeof why, "healthy for %d cycles after promotion (p99 %u us)", R.watch_cycles,
             rt_p99_us(&S.w[R.base], R.watch_cycles));
    finish("rollout_commit", why);
}

/* Verify a version's model file against the digest pinned at build time.
 * Returns 0 if OK (or no model declared), -1 with a reason otherwise. */
static int verify_model(const version_t *v, char *why, size_t whylen)
{
    if (!v->model[0]) return 0;
    char got[65];
    if (sha256_file_hex(v->model, got) != 0) {
        snprintf(why, whylen, "model integrity: cannot read %s", v->model);
    } else if (!v->sha256[0]) {
        snprintf(why, whylen, "model integrity: no pinned sha256 for %s", v->id);
    } else if (strcmp(got, v->sha256) != 0) {
        snprintf(why, whylen, "model integrity: sha256 mismatch for %s (pinned %.12s..., file %.12s...)",
                 v->id, v->sha256, got);
    } else {
        logf_json("\"ev\":\"integrity\",\"w\":\"%s\",\"v\":\"%s\",\"ok\":1,\"sha256\":\"%s\"",
                  v->workload, v->id, got);
        return 0;
    }
    logf_json("\"ev\":\"integrity\",\"w\":\"%s\",\"v\":\"%s\",\"ok\":0,\"msg\":\"%s\"",
              v->workload, v->id, why);
    return -1;
}

/* Boot-time check of the active versions (logged; the system still starts). */
void ro_verify_active(void)
{
    for (int i = 0; i < S.nw; i++) {
        const version_t *v = S.w[i].version[0] ? find_version(S.w[i].name, S.w[i].version) : NULL;
        char why[192];
        if (v && verify_model(v, why, sizeof why) != 0)
            fprintf(stderr, "supervisor: WARNING %s\n", why);
    }
}

/* ----------------------------------------------------------- requests -- */

int ro_request(const char *workload, const char *version, char *why, size_t whylen)
{
    if (R.state != RO_IDLE) {
        snprintf(why, whylen, "rollout already in progress (%s)", ro_state_str(R.state));
        return -1;
    }
    int b = find_active(workload);
    if (b < 0) { snprintf(why, whylen, "no active workload '%s'", workload); return -1; }
    const version_t *v = find_version(workload, version);
    if (!v) { snprintf(why, whylen, "unknown version '%s' for %s", version, workload); return -1; }
    if (!strcmp(S.w[b].version, version)) { snprintf(why, whylen, "%s already runs %s", workload, version); return -1; }

    int c = -1;
    for (int i = 0; i < S.nw; i++) if (!S.w[i].in_use) { c = i; break; }
    if (c < 0) {
        if (S.nw >= SENTINEL_MAX_WORKLOADS) { snprintf(why, whylen, "no free workload slot"); return -1; }
        c = S.nw++;
    }

    workload_t *base = &S.w[b], *cand = &S.w[c];
    char base_name[SENTINEL_NAME_LEN];
    snprintf(base_name, sizeof base_name, "%s", base->name);
    memcpy(cand, base, sizeof *cand);
    if ((size_t)snprintf(cand->name, sizeof cand->name, "%s~%s", base_name, version) >= sizeof cand->name) {
        snprintf(why, whylen, "candidate name too long");
        return -1;
    }
    cand->crit = SENTINEL_CRIT_BEST_EFFORT;
    cand->prio = R.shadow_prio;
    cand->runmask = R.shadow_runmask ? R.shadow_runmask : base->runmask;
    cand->role = SENTINEL_ROLE_SHADOW;
    cand->shadow_of = b;
    cand->on_failure = FAIL_IGNORE;
    cand->max_restarts = 0;
    snprintf(cand->version, sizeof cand->version, "%s", version);
    set_argv(cand, v->args);
    cand->pid = 0; cand->alive = false; cand->registered = false; cand->stalled = false;
    cand->restarts = 0; cand->restart_at_ns = 0; cand->cycles = 0; cand->misses = 0;
    cand->last_unhealthy_ns = 0; cand->busy = false;
    reset_window(cand);
    cand->in_use = true;

    R.base = b;
    R.cand = c;
    snprintf(R.from, sizeof R.from, "%s", base->version);
    snprintf(R.to, sizeof R.to, "%s", version);
    snprintf(R.from_args, sizeof R.from_args, "%s", base->args);

    logf_json("\"ev\":\"config\",\"w\":\"%s\",\"crit\":\"best_effort\",\"prio\":%d,\"runmask\":%u,"
              "\"period_us\":%llu,\"deadline_us\":%llu,\"v\":\"%s\",\"role\":\"shadow\"",
              cand->name, cand->prio, cand->runmask, (unsigned long long)(cand->period_ns / 1000),
              (unsigned long long)(cand->deadline_ns / 1000), version);
    logf_json("\"ev\":\"rollout_start\",\"w\":\"%s\",\"from\":\"%s\",\"to\":\"%s\",\"cand\":\"%s\","
              "\"shadow_cycles\":%d,\"budget_us\":%llu,\"max_miss_rate\":%.3f",
              base->name, R.from, R.to, cand->name, R.shadow_cycles,
              (unsigned long long)(budget_ns(base) / 1000), R.max_miss_rate);
    printf("supervisor: ROLLOUT start %s %s->%s (shadow on 0x%x)\n", base->name, R.from, R.to,
           cand->runmask);
    set_state(RO_SHADOW);
    char iwhy[192];
    if (verify_model(v, iwhy, sizeof iwhy) != 0) {     /* checked before anything runs */
        reject(iwhy);
        snprintf(why, whylen, "%s", iwhy);
        return -1;
    }
    if (spawn_workload(c) != 0) {
        reject("candidate failed to start");
        snprintf(why, whylen, "candidate failed to start");
        return -1;
    }
    snprintf(why, whylen, "shadow started: %s", cand->name);
    status_refresh();
    return 0;
}

int ro_manual_rollback(const char *workload, char *why, size_t whylen)
{
    if (R.state != RO_WATCH || strcmp(S.w[R.base].name, workload) != 0) {
        snprintf(why, whylen, "nothing to roll back for %s (state %s)", workload, ro_state_str(R.state));
        return -1;
    }
    rollback("manual rollback requested");
    snprintf(why, whylen, "rolled back to %s", R.from);
    return 0;
}

/* -------------------------------------------------------------- promote -- */

static void promote(sentinel_reply_t *rep)
{
    workload_t *b = &S.w[R.base], *c = &S.w[R.cand];
    uint32_t sp99 = rt_p99_us(c, R.shadow_cycles);
    uint64_t now = sentinel_now_ns();

    pthread_mutex_lock(&S.w_mu);
    pid_t old = b->alive ? b->pid : 0;
    b->pid = c->pid;                 /* the candidate process takes the slot */
    b->alive = true;
    b->registered = true;
    c->in_use = false;
    c->alive = false;
    pthread_mutex_unlock(&S.w_mu);
    if (old > 0) kill(old, SIGTERM);

    snprintf(b->version, sizeof b->version, "%s", R.to);
    set_argv(b, c->args);            /* restarts now use the new version     */
    reset_window(b);
    b->last_hb_ns = now;
    b->stalled = false;
    b->restarts = 0;
    R.watch_start_cycles = b->cycles;
    R.cand = -1;

    /* The reply to this very heartbeat carries the new identity and the
     * active slot's scheduling; the client adopts them before its next cycle. */
    rep->workload_id = R.base;
    rep->role = SENTINEL_ROLE_ACTIVE;
    rep->prio = b->prio;
    rep->runmask = b->runmask;

    logf_json("\"ev\":\"promote\",\"w\":\"%s\",\"from\":\"%s\",\"to\":\"%s\",\"pid\":%d,"
              "\"shadow_p99_us\":%u,\"waited_ms\":%llu", b->name, R.from, R.to, (int)b->pid, sp99,
              (unsigned long long)((now - R.t_state_ns) / 1000000));
    printf("supervisor: ROLLOUT promote %s %s->%s (pid %d)\n", b->name, R.from, R.to, (int)b->pid);
    log_flush();
    set_state(RO_WATCH);
    status_refresh();
}

/* --------------------------------------------------------------- events -- */

static void shadow_verdict(void)
{
    workload_t *b = &S.w[R.base], *c = &S.w[R.cand];
    uint32_t p99 = rt_p99_us(c, R.shadow_cycles);
    uint32_t base_p99 = rt_p99_us(b, R.shadow_cycles);
    double miss_rate = c->cycles ? (double)c->misses / (double)c->cycles : 1.0;
    uint64_t bud = budget_ns(b);
    bool pass = miss_rate <= R.max_miss_rate && (uint64_t)p99 * 1000ull <= bud;

    logf_json("\"ev\":\"shadow_verdict\",\"w\":\"%s\",\"to\":\"%s\",\"pass\":%d,\"cycles\":%llu,"
              "\"misses\":%llu,\"miss_rate\":%.4f,\"p99_us\":%u,\"budget_us\":%llu,\"active_p99_us\":%u",
              b->name, R.to, pass, (unsigned long long)c->cycles, (unsigned long long)c->misses,
              miss_rate, p99, (unsigned long long)(bud / 1000), base_p99);
    if (pass) {
        printf("supervisor: ROLLOUT shadow PASS %s %s (p99 %u us, %llu/%llu misses)\n", b->name, R.to,
               p99, (unsigned long long)c->misses, (unsigned long long)c->cycles);
        set_state(RO_WAIT_SAFE);
        logf_json("\"ev\":\"safe_point_wait\",\"w\":\"%s\",\"safe_point\":\"%s\"", b->name, R.safe_point);
    } else {
        char why[160];
        if ((uint64_t)p99 * 1000ull > bud)
            snprintf(why, sizeof why, "shadow p99 %.1f ms over budget %.1f ms", p99 / 1000.0, bud / 1e6);
        else
            snprintf(why, sizeof why, "shadow miss rate %.1f%% over %.1f%%", miss_rate * 100,
                     R.max_miss_rate * 100);
        reject(why);
    }
}

static bool safe_point_reached(void)
{
    if (!R.safe_point[0]) return true;
    int sp = find_idx(R.safe_point);
    return sp >= 0 && S.w[sp].alive && !S.w[sp].stalled && !S.w[sp].busy;
}

void ro_on_heartbeat(int idx, sentinel_reply_t *rep)
{
    switch (R.state) {
    case RO_SHADOW:
        if (idx == R.cand && S.w[idx].cycles >= (uint64_t)R.shadow_cycles) shadow_verdict();
        break;
    case RO_WAIT_SAFE:
        if (safe_point_reached()) {
            logf_json("\"ev\":\"safe_point\",\"w\":\"%s\",\"waited_ms\":%llu", S.w[R.base].name,
                      (unsigned long long)((sentinel_now_ns() - R.t_state_ns) / 1000000));
            set_state(RO_PROMOTE);
        }
        break;
    case RO_PROMOTE:
        if (idx == R.cand) promote(rep);
        break;
    case RO_WATCH: {
        if (idx != R.base) break;
        workload_t *b = &S.w[idx];
        if (b->miss_count >= b->miss_threshold) {
            char why[96];
            snprintf(why, sizeof why, "%d/%d deadline misses after promotion", b->miss_count,
                     b->miss_window);
            rollback(why);
        } else if (b->cycles - R.watch_start_cycles >= (uint64_t)R.watch_cycles) {
            commit();
        }
        break;
    }
    case RO_IDLE:
        break;
    }
}

void ro_on_tick(uint64_t now)
{
    uint64_t age = now - R.t_state_ns;
    switch (R.state) {
    case RO_SHADOW: {
        workload_t *c = &S.w[R.cand];
        uint64_t limit = (uint64_t)R.shadow_cycles * c->period_ns * 4 + 2000000000ull;
        if (c->stalled) reject("shadow candidate stopped sending heartbeats");
        else if (age > limit) reject("shadow evaluation timed out");
        break;
    }
    case RO_WAIT_SAFE:
        if (safe_point_reached()) {
            logf_json("\"ev\":\"safe_point\",\"w\":\"%s\",\"waited_ms\":%llu", S.w[R.base].name,
                      (unsigned long long)(age / 1000000));
            set_state(RO_PROMOTE);
        } else if (age > R.idle_timeout_ns) {
            ro_abort("no safe point: safe-point workload stayed busy");
        }
        break;
    case RO_PROMOTE:
        if (age > 1000000000ull) ro_abort("candidate did not take over within 1 s");
        break;
    case RO_WATCH:
        if (S.w[R.base].stalled) rollback("stalled after promotion");
        break;
    case RO_IDLE:
        break;
    }
}

void ro_on_exit(int idx)
{
    if ((R.state == RO_SHADOW || R.state == RO_WAIT_SAFE || R.state == RO_PROMOTE) && idx == R.cand)
        reject("candidate crashed during shadow evaluation");
    else if (R.state == RO_WATCH && idx == R.base)
        rollback("crashed after promotion");
}

int ro_status_json(char *buf, size_t len)
{
    if (R.state == RO_IDLE) {
        return snprintf(buf, len,
                        "{\"state\":\"IDLE\",\"commits\":%d,\"rejects\":%d,\"rollbacks\":%d,"
                        "\"last\":\"%s\"}", R.n_commit, R.n_reject, R.n_rollback, R.last_verdict);
    }
    const workload_t *b = &S.w[R.base];
    int n = snprintf(buf, len, "{\"state\":\"%s\",\"workload\":\"%s\",\"from\":\"%s\",\"to\":\"%s\","
                     "\"for_ms\":%llu", ro_state_str(R.state), b->name, R.from, R.to,
                     (unsigned long long)((sentinel_now_ns() - R.t_state_ns) / 1000000));
    if (R.cand >= 0 && (size_t)n < len) {
        const workload_t *c = &S.w[R.cand];
        n += snprintf(buf + n, len - (size_t)n, ",\"shadow\":{\"cycles\":%llu,\"target\":%d,"
                      "\"misses\":%llu,\"p99_us\":%u}", (unsigned long long)c->cycles, R.shadow_cycles,
                      (unsigned long long)c->misses, rt_p99_us(c, R.shadow_cycles));
    }
    if (R.state == RO_WATCH && (size_t)n < len)
        n += snprintf(buf + n, len - (size_t)n, ",\"watched\":%llu,\"watch_target\":%d",
                      (unsigned long long)(b->cycles - R.watch_start_cycles), R.watch_cycles);
    if ((size_t)n < len)
        n += snprintf(buf + n, len - (size_t)n, ",\"commits\":%d,\"rejects\":%d,\"rollbacks\":%d}",
                      R.n_commit, R.n_reject, R.n_rollback);
    return n;
}
