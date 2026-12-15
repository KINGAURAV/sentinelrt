/*
 * control_loop: the SAFETY workload (default 100 Hz, 10 ms deadline).
 *
 * Simulates a warehouse robot driving down an aisle toward an obstacle.
 * Three control laws, chosen every cycle:
 *
 *   AI path   (mode NOMINAL and detection is fresh):
 *             speed scales with AI-estimated distance -> fast and efficient.
 *   FALLBACK  (mode DEGRADED, or detection stale):
 *             conservative creep using the last trusted distance, stop margin
 *             grows with detection age. Never trusts stale AI output.
 *   STOP      (mode SAFE): command zero velocity.
 *
 * The point of the demo: whatever happens to perception (overload, crash,
 * starvation), this loop keeps its deadline and switches law within one cycle.
 *
 * With a safety_gate running, this loop is the AI POLICY: it only proposes a
 * velocity (MsgSend to "sentinel-gate"); the gate owns the motors and decides.
 * Without a gate it drives the simulated robot directly (standalone mode).
 *
 * Fault injection: slay -s SIGUSR1 control_loop   toggle POLICY HALLUCINATION
 *                  (proposes 3.0 m/s regardless of obstacles, humans or mode)
 *
 * Usage: control_loop [-p prio] [-T period_us] [-s stale_ms] [-w work_us]
 */
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "../common/protocol.h"
#include "../common/sentinel.h"
#include "../common/world.h"

static volatile sig_atomic_t g_halluc = 0;
static void on_sig(int sig) { if (sig == SIGUSR1) g_halluc = !g_halluc; }

#define V_MAX        1.5    /* m/s  AI path top speed          */
#define V_CREEP      0.3    /* m/s  fallback speed             */
#define STOP_MARGIN  0.5    /* m    always stop this far away  */
#define AISLE_LEN   20.0    /* m                               */
#define DWELL_NS    1000000000ull  /* pick-up stop at each obstacle: the swap safe point */

static void busy_work_us(uint64_t us)
{
    /* Stand-in for real control math (state estimation, PID, kinematics). */
    uint64_t end = sentinel_now_ns() + us * 1000ull;
    volatile double x = 0.0;
    while (sentinel_now_ns() < end) x += sin(x + 1.0);
}

int main(int argc, char **argv)
{
    int prio = 50;
    uint64_t period_us = 10000, stale_ms = 100, work_us = 1000;
    int opt;
    while ((opt = getopt(argc, argv, "p:T:s:w:")) != -1) {
        switch (opt) {
        case 'p': prio = atoi(optarg); break;
        case 'T': period_us = strtoull(optarg, NULL, 0); break;
        case 's': stale_ms = strtoull(optarg, NULL, 0); break;
        case 'w': work_us = strtoull(optarg, NULL, 0); break;
        default:
            fprintf(stderr, "usage: %s [-p prio] [-T period_us] [-s stale_ms] [-w work_us]\n", argv[0]);
            return 2;
        }
    }

    struct sigaction sa = { .sa_handler = on_sig };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);

    world_t *world = world_map(1);
    if (!world) return 1;

    sentinel_ctx_t s;
    if (sentinel_init(&s, "control_loop", prio, period_us) != 0) return 1;

    /* Connect to the safety gate if one is running; it owns the world. */
    int gate = name_open(SENTINEL_GATE_NAME, 0);
    if (gate == -1) {
        printf("control_loop: no safety gate, driving directly (standalone)\n");
        atomic_store(&world->robot_pos_m, 0.0);
        atomic_store(&world->obstacle_pos_m, AISLE_LEN);
        atomic_store(&world->human_pos_m, -1.0);
    } else {
        printf("control_loop: proposing to safety gate\n");
    }
    uint32_t prop_seq = 0;
    int was_halluc = 0;

    const double dt = (double)s.period_ns / 1e9;
    double last_trusted_dist = 0.0;      /* assume the worst until we see data */
    uint64_t last_trusted_t = 0;
    const char *law_names[] = { "AI", "FALLBACK", "STOP" };
    int last_law = -1;
    uint64_t dwell_until = 0;           /* > now: stopped for a pick-up (idle) */

    for (;;) {
        if (sentinel_wait_period(&s) != 0) return 1;
        uint64_t now = sentinel_now_ns();

        double dist = 0.0, conf = 0.0;
        uint64_t t_det, frame;
        int have = world_read_detection(world, &dist, &conf, &t_det, &frame);
        uint64_t age_ms = have ? (now - t_det) / 1000000ull : UINT64_MAX;
        int fresh = have && age_ms <= stale_ms && conf >= 0.5;
        if (fresh) { last_trusted_dist = dist; last_trusted_t = t_det; }

        double pos = atomic_load(&world->robot_pos_m);
        double v;
        int law;
        if (s.last_mode == SENTINEL_MODE_SAFE) {
            law = 2; v = 0.0;
        } else if (s.last_mode == SENTINEL_MODE_NOMINAL && fresh) {
            law = 0;
            v = fmin(V_MAX, fmax(0.0, (dist - STOP_MARGIN) * 0.8));
        } else {
            law = 1;
            /* Dead-reckon how far we've moved since the last trusted reading;
             * widen the margin with age so uncertainty is paid for in speed. */
            double since_s = last_trusted_t ? (double)(now - last_trusted_t) / 1e9 : 1e9;
            double est = last_trusted_dist - V_CREEP * since_s;
            double margin = STOP_MARGIN + 0.5 * fmin(since_s, 4.0);
            v = (est > margin) ? V_CREEP : 0.0;
        }

        if (g_halluc != was_halluc) {
            was_halluc = g_halluc;
            printf("control_loop: policy hallucination %s\n", was_halluc ? "ON" : "OFF");
            sentinel_trace(SENTINEL_TRACE_FAULT, "policy hallucination=%d", was_halluc);
            sentinel_event(&s, "\"kind\":\"fault\",\"what\":\"policy_hallucination\",\"on\":%d", was_halluc);
        }
        if (was_halluc) v = 3.0;            /* broken policy output */

        busy_work_us(work_us);

        double obstacle = atomic_load(&world->obstacle_pos_m);
        double speed;
        if (gate != -1) {
            /* Policy proposes; the gate decides and moves the robot. */
            gate_propose_msg_t m = { .type = SENTINEL_GATE_PROPOSE, .seq = prop_seq++, .v_mps = v,
                                     .t_ns = sentinel_now_ns() };
            gate_reply_t rep;
            if (MsgSend(gate, &m, sizeof m, &rep, sizeof rep) == -1) {
                perror("control_loop: gate");
                name_close(gate);
                gate = -1;                  /* the gate's dead-man stop takes over */
            }
            pos = atomic_load(&world->robot_pos_m);
            speed = atomic_load(&world->robot_speed_mps);
        } else {
            pos += v * dt;
            if (pos >= obstacle - 0.05) {
                pos = obstacle - 0.05;
                v = 0.0;
                printf("control_loop: !!! COLLISION at %.2f m\n", pos);
            }
            if (pos > 1e6) pos = 0.0;
            atomic_store(&world->robot_pos_m, pos);
            atomic_store(&world->robot_speed_mps, v);
            speed = v;
        }
        /* Demo loop: when stopped at the obstacle, dwell 1 s to "pick it up",
         * then place a new one further down the aisle. During the dwell the
         * robot is idle: that is the safe point for model swaps. */
        if (dwell_until == 0 && speed < 0.01 && obstacle - pos < STOP_MARGIN + 0.15)
            dwell_until = now + DWELL_NS;
        if (dwell_until && now >= dwell_until) {
            atomic_store(&world->obstacle_pos_m, pos + 5.0 + (double)(s.seq % 7));
            dwell_until = 0;
        }
        sentinel_set_busy(&s, dwell_until == 0);

        if (law != last_law) {
            printf("control_loop: law -> %s (mode=%d det_age=%llums)\n", law_names[law],
                   s.last_mode, (unsigned long long)(age_ms == UINT64_MAX ? 0 : age_ms));
            sentinel_trace(SENTINEL_TRACE_MODE, "control law %s", law_names[law]);
            last_law = law;
        }

        sentinel_heartbeat(&s);
    }
}
