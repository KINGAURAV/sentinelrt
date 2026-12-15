/*
 * safety_gate: "AI proposes, real time decides", for actuator commands.
 *
 * A small, auditable SAFETY workload that OWNS the motors. The AI policy
 * (control_loop) can only PROPOSE a velocity over QNX message passing; every
 * 10 ms the gate applies the latest proposal only after checking it against:
 *
 *   VMAX     absolute speed limit
 *   STOP     braking distance: v <= sqrt(2 * decel * (d_obstacle - margin))
 *   HUMAN    speed-and-separation zones: slow within human_slow_m, stop
 *            within human_stop_m (cf. ISO/TS 15066)
 *   DEADMAN  no fresh proposal within deadman_ms -> controlled stop
 *            (covers a hung or crashed policy)
 *   ACCEL    acceleration limit (smoothing; not reported as a violation)
 *
 * Distances come from the gate's own "safety lidar" (here: the simulated
 * world), not from the AI perception it is protecting against, as in real
 * safety-rated designs. Interventions are reported to the supervisor log as
 * episodes (start/end, peak proposed vs allowed) via sentinel_event().
 *
 * Usage: safety_gate [-v vmax] [-a accel] [-d decel] [-m margin]
 *                    [-s human_slow_m] [-S human_stop_m] [-H human_speed]
 *                    [-k deadman_ms]
 */
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "../common/protocol.h"
#include "../common/sentinel.h"
#include "../common/world.h"

static struct {
    double vmax, accel, decel, margin, human_slow, human_stop, human_speed;
    uint64_t deadman_ns;
} P = { 1.5, 1.5, 3.0, 0.5, 2.0, 1.0, 0.3, 30000000ull };

/* Latest proposal, written by the server thread, read by the periodic one. */
static _Atomic double   g_prop_v;
static _Atomic uint64_t g_prop_t;        /* 0 = never */
static _Atomic uint32_t g_prop_n;

static world_t *W;
static sentinel_ctx_t S_ctx;
static int g_prio;
static uint32_t g_mask;

static const char *rule_name(uint32_t r)
{
    switch (r) {
    case GATE_RULE_VMAX:    return "vmax";
    case GATE_RULE_STOP:    return "stopping_distance";
    case GATE_RULE_HUMAN:   return "human_zone";
    case GATE_RULE_DEADMAN: return "deadman";
    default:                return "?";
    }
}

/* Limits from the safety sensor; returns the allowed speed and the rules
 * that are binding (below the proposal). */
static double allowed_speed(double proposed, double pos, uint32_t *rules, double *d_obs, double *d_hum)
{
    double lim = proposed;
    *rules = 0;
    if (lim > P.vmax) { lim = P.vmax; *rules |= GATE_RULE_VMAX; }

    double obstacle = atomic_load(&W->obstacle_pos_m);
    *d_obs = obstacle - pos;
    double room = *d_obs - P.margin;
    double vstop = room > 0 ? sqrt(2.0 * P.decel * room) : 0.0;
    if (lim > vstop) { lim = vstop; *rules |= GATE_RULE_STOP; }

    double human = atomic_load(&W->human_pos_m);
    *d_hum = human >= 0 ? human - pos : -1;
    if (*d_hum >= 0) {
        double vh = *d_hum <= P.human_stop ? 0.0 : *d_hum <= P.human_slow ? P.human_speed : INFINITY;
        if (lim > vh) { lim = vh; *rules |= GATE_RULE_HUMAN; }
    }
    if (lim < 0) lim = 0;
    return lim;
}

/* ---------------------------------------------------------- server -- */

static void *server(void *arg)
{
    (void)arg;
    sentinel_apply_sched(g_prio, g_mask);
    name_attach_t *att = name_attach(NULL, SENTINEL_GATE_NAME, 0);
    if (!att) { perror("safety_gate: name_attach"); return NULL; }
    union { uint16_t type; struct _pulse pulse; gate_propose_msg_t prop; } msg;
    for (;;) {
        int rcvid = MsgReceive(att->chid, &msg, sizeof msg, NULL);
        if (rcvid == -1) { if (errno != EINTR) perror("safety_gate: MsgReceive"); continue; }
        if (rcvid == 0) {
            if (msg.pulse.code == _PULSE_CODE_DISCONNECT) ConnectDetach(msg.pulse.scoid);
            continue;
        }
        if (msg.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
        if (msg.type != SENTINEL_GATE_PROPOSE) { MsgError(rcvid, ENOSYS); continue; }

        double v = msg.prop.v_mps;
        if (!isfinite(v)) v = 0.0;                    /* NaN/inf from a broken policy */
        atomic_store(&g_prop_v, v);
        atomic_store(&g_prop_t, sentinel_now_ns());
        atomic_fetch_add(&g_prop_n, 1);

        gate_reply_t rep = { 0 };
        double dob, dhu;
        rep.v_allowed = allowed_speed(v, atomic_load(&W->robot_pos_m), &rep.rules, &dob, &dhu);
        MsgReply(rcvid, EOK, &rep, sizeof rep);
    }
    return NULL;
}

/* ------------------------------------------------------ periodic -- */

#define EPISODE_HOLD_NS 200000000ull   /* an episode ends after 200 ms clear (no flicker) */

typedef struct {
    bool     active;
    uint64_t t0;
    uint64_t t_last_on;
    double   max_proposed, min_allowed, min_d_human, peak_speed;
    uint64_t cycles;
} episode_t;

static episode_t ep[5];       /* indexed by bit position of the rule */

static void episode_update(int bit, bool on, uint64_t now, double proposed, double allowed,
                           double d_hum, double v)
{
    episode_t *e = &ep[bit];
    uint32_t rule = 1u << bit;
    if (on) e->t_last_on = now;
    if (on && !e->active) {
        *e = (episode_t){ .active = true, .t0 = now, .t_last_on = now, .max_proposed = proposed,
                          .min_allowed = allowed, .min_d_human = d_hum >= 0 ? d_hum : 1e9, .peak_speed = v };
        sentinel_event(&S_ctx, "\"kind\":\"gate\",\"rule\":\"%s\",\"phase\":\"start\",\"proposed\":%.2f,"
                       "\"allowed\":%.2f", rule_name(rule), proposed, allowed);
        sentinel_trace(SENTINEL_TRACE_FAULT, "gate %s start p=%.2f a=%.2f", rule_name(rule), proposed, allowed);
    } else if (on) {
        if (proposed > e->max_proposed) e->max_proposed = proposed;
        if (allowed < e->min_allowed) e->min_allowed = allowed;
        if (d_hum >= 0 && d_hum < e->min_d_human) e->min_d_human = d_hum;
        if (v > e->peak_speed) e->peak_speed = v;
        e->cycles++;
    } else if (e->active && now - e->t_last_on >= EPISODE_HOLD_NS) {
        e->active = false;
        now = e->t_last_on;                 /* duration up to the last binding cycle */
        if (rule == GATE_RULE_HUMAN)
            sentinel_event(&S_ctx, "\"kind\":\"gate\",\"rule\":\"%s\",\"phase\":\"end\",\"ms\":%llu,"
                           "\"max_proposed\":%.2f,\"min_allowed\":%.2f,\"peak_speed\":%.2f,\"min_d_human\":%.2f",
                           rule_name(rule), (unsigned long long)((now - e->t0) / 1000000), e->max_proposed,
                           e->min_allowed, e->peak_speed, e->min_d_human);
        else
            sentinel_event(&S_ctx, "\"kind\":\"gate\",\"rule\":\"%s\",\"phase\":\"end\",\"ms\":%llu,"
                           "\"max_proposed\":%.2f,\"min_allowed\":%.2f,\"peak_speed\":%.2f",
                           rule_name(rule), (unsigned long long)((now - e->t0) / 1000000), e->max_proposed,
                           e->min_allowed, e->peak_speed);
        sentinel_trace(SENTINEL_TRACE_FAULT, "gate %s end", rule_name(rule));
    }
}

int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "v:a:d:m:s:S:H:k:")) != -1) {
        switch (opt) {
        case 'v': P.vmax = atof(optarg); break;
        case 'a': P.accel = atof(optarg); break;
        case 'd': P.decel = atof(optarg); break;
        case 'm': P.margin = atof(optarg); break;
        case 's': P.human_slow = atof(optarg); break;
        case 'S': P.human_stop = atof(optarg); break;
        case 'H': P.human_speed = atof(optarg); break;
        case 'k': P.deadman_ns = strtoull(optarg, NULL, 0) * 1000000ull; break;
        default:
            fprintf(stderr, "usage: %s [-v vmax] [-a accel] [-d decel] [-m margin] [-s slow_m] [-S stop_m] "
                            "[-H human_speed] [-k deadman_ms]\n", argv[0]);
            return 2;
        }
    }

    W = world_map(1);
    if (!W) return 1;
    /* The gate owns the actuators, so it initialises the world. */
    atomic_store(&W->robot_pos_m, 0.0);
    atomic_store(&W->robot_speed_mps, 0.0);
    atomic_store(&W->obstacle_pos_m, 20.0);
    atomic_store(&W->human_pos_m, -1.0);
    atomic_store(&W->collisions, 0);

    if (sentinel_init(&S_ctx, "safety_gate", 54, 10000) != 0) return 1;
    g_prio = S_ctx.prio;
    g_mask = S_ctx.runmask;
    pthread_t th;
    pthread_create(&th, NULL, server, NULL);
    printf("safety_gate: owning actuators; vmax %.1f m/s, decel %.1f m/s2, human zones %.1f/%.1f m, "
           "deadman %llu ms\n", P.vmax, P.decel, P.human_slow, P.human_stop,
           (unsigned long long)(P.deadman_ns / 1000000));

    const double dt = (double)S_ctx.period_ns / 1e9;
    double v = 0.0;
    bool colliding = false;
    for (;;) {
        if (sentinel_wait_period(&S_ctx) != 0) return 1;
        uint64_t now = sentinel_now_ns();
        double pos = atomic_load(&W->robot_pos_m);

        uint64_t pt = atomic_load(&g_prop_t);
        bool fresh = pt && now - pt <= P.deadman_ns;
        double proposed = fresh ? atomic_load(&g_prop_v) : 0.0;
        uint32_t rules;
        double d_obs, d_hum;
        double allowed = allowed_speed(proposed, pos, &rules, &d_obs, &d_hum);
        if (!fresh && pt) rules |= GATE_RULE_DEADMAN;

        /* Acceleration limit up, braking limit down (never brake harder than decel). */
        double target = allowed;
        if (target > v + P.accel * dt) target = v + P.accel * dt;
        if (target < v - P.decel * dt) target = v - P.decel * dt;
        if (target < 0) target = 0;
        v = target;

        pos += v * dt;
        double obstacle = atomic_load(&W->obstacle_pos_m);
        if (pos >= obstacle - 0.05) {               /* should never happen with STOP active */
            pos = obstacle - 0.05;
            v = 0.0;
            if (!colliding) {
                atomic_fetch_add(&W->collisions, 1);
                sentinel_event(&S_ctx, "\"kind\":\"collision\",\"pos\":%.2f", pos);
                printf("safety_gate: !!! COLLISION at %.2f m\n", pos);
            }
            colliding = true;
        } else {
            colliding = false;
        }
        atomic_store(&W->robot_pos_m, pos);
        atomic_store(&W->robot_speed_mps, v);
        atomic_store(&W->gate_proposed, proposed);         /* for the console */
        atomic_store(&W->gate_allowed, allowed);
        atomic_store(&W->gate_rules, rules);

        /* Report binding rules as episodes (vmax/stop/human only when they
         * actually cut the proposal by more than 5 cm/s). */
        bool cut = proposed - allowed > 0.05;
        episode_update(0, cut && (rules & GATE_RULE_VMAX), now, proposed, allowed, d_hum, v);
        episode_update(1, cut && (rules & GATE_RULE_STOP) && !(rules & GATE_RULE_HUMAN), now, proposed, allowed, d_hum, v);
        episode_update(2, (rules & GATE_RULE_HUMAN) != 0, now, proposed, allowed, d_hum, v);
        episode_update(3, (rules & GATE_RULE_DEADMAN) != 0, now, proposed, allowed, d_hum, v);

        sentinel_heartbeat(&S_ctx);
    }
}
