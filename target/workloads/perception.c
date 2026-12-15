/*
 * perception: the MISSION workload, a stand-in for an AI vision model
 * (default 30 Hz, 33 ms deadline, ~12 ms of CPU "inference" per frame).
 *
 * Fault injection, from any shell on the target:
 *   slay -s SIGUSR1 perception    toggle OVERLOAD (inference cost x20)
 *   slay -s SIGUSR2 perception    CRASH (abort, supervisor restarts it)
 *   slay -s SIGHUP  perception    toggle GARBAGE output (low confidence)
 *   slay -s SIGWINCH perception   toggle THERMAL RAMP (cost +100 us per cycle,
 *                                 ~3 ms/s: a gradual slowdown, like throttling)
 *
 * Rollouts: when started as a shadow candidate (SENTINEL_ROLE=shadow) it runs
 * full inference but publishes nothing; once promoted (via the heartbeat
 * reply) it starts publishing on its next cycle.
 *   -V <version>   version label for logs/trace (e.g. v2)
 *   -M <file>      model file to load (its SHA-256 was verified by the supervisor)
 *   -L <cycles>    SIMULATED production-only regression: after this many
 *                  cycles as the ACTIVE model, inference cost x4. Passes
 *                  shadow evaluation, fails after promotion -> rollback demo.
 *
 * Usage: perception [-p prio] [-T period_us] [-c cost_us] [-x factor] [-V ver] [-L cycles]
 */
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

#include "../common/sentinel.h"
#include "../common/world.h"

static volatile sig_atomic_t g_overload = 0;
static volatile sig_atomic_t g_crash = 0;
static volatile sig_atomic_t g_garbage = 0;
static volatile sig_atomic_t g_ramp = 0;

static void on_sig(int sig)
{
    if (sig == SIGUSR1) g_overload = !g_overload;
    if (sig == SIGUSR2) g_crash = 1;
    if (sig == SIGHUP)  g_garbage = !g_garbage;
    if (sig == SIGWINCH) g_ramp = !g_ramp;
}

static void inference_us(uint64_t us)
{
    /* Burns CPU like a real model would (no sleeping: inference is compute). */
    uint64_t end = sentinel_now_ns() + us * 1000ull;
    volatile double acc = 0.0;
    while (sentinel_now_ns() < end)
        for (int i = 0; i < 64; i++) acc += tanh(acc * 0.5 + i);
}

int main(int argc, char **argv)
{
    int prio = 20;
    uint64_t period_us = 33333, cost_us = 12000, factor = 20, regress_after = 0;
    const char *version = "v1", *model = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "p:T:c:x:V:L:M:")) != -1) {
        switch (opt) {
        case 'p': prio = atoi(optarg); break;
        case 'T': period_us = strtoull(optarg, NULL, 0); break;
        case 'c': cost_us = strtoull(optarg, NULL, 0); break;
        case 'x': factor = strtoull(optarg, NULL, 0); break;
        case 'V': version = optarg; break;
        case 'L': regress_after = strtoull(optarg, NULL, 0); break;
        case 'M': model = optarg; break;
        default:
            fprintf(stderr, "usage: %s [-p prio] [-T period_us] [-c cost_us] [-x factor] [-V ver] [-L cycles]\n", argv[0]);
            return 2;
        }
    }

    struct sigaction sa = { .sa_handler = on_sig };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGWINCH, &sa, NULL);

    if (model) {                        /* "load" the model blob */
        FILE *mf = fopen(model, "rb");
        if (!mf) { perror(model); return 1; }
        fseek(mf, 0, SEEK_END);
        long sz = ftell(mf);
        fclose(mf);
        printf("perception: %s loaded model %s (%ld bytes)\n", version, model, sz);
    }

    world_t *world = world_map(1);
    if (!world) return 1;

    sentinel_ctx_t s;
    if (sentinel_init(&s, "perception", prio, period_us) != 0) return 1;

    printf("perception: %s starting as %s (cost %llu us)\n", version,
           sentinel_is_active(&s) ? "ACTIVE" : "SHADOW", (unsigned long long)cost_us);
    int was_overloaded = 0, was_active = sentinel_is_active(&s);
    uint64_t frame = 0, active_cycles = 0, ramp_extra = 0;
    int was_ramping = 0;
    unsigned seed = 12345;

    for (;;) {
        if (sentinel_wait_period(&s) != 0) return 1;

        if (g_crash) {
            sentinel_trace(SENTINEL_TRACE_FAULT, "perception CRASH injected");
            fprintf(stderr, "perception: injected crash\n");
            abort();
        }
        if (g_overload != was_overloaded) {
            was_overloaded = g_overload;
            sentinel_trace(SENTINEL_TRACE_FAULT, "perception overload=%d", was_overloaded);
            printf("perception: overload %s\n", was_overloaded ? "ON" : "OFF");
        }

        /* "Capture" the frame now: this timestamp is what staleness is judged on. */
        uint64_t t_capture = sentinel_now_ns();
        double truth = atomic_load(&world->obstacle_pos_m) - atomic_load(&world->robot_pos_m);

        if (sentinel_is_active(&s) != was_active) {
            was_active = sentinel_is_active(&s);
            printf("perception: %s promoted to ACTIVE\n", version);
        }
        if (g_ramp != was_ramping) {
            was_ramping = g_ramp;
            ramp_extra = 0;
            sentinel_trace(SENTINEL_TRACE_FAULT, "perception ramp=%d", was_ramping);
            printf("perception: thermal ramp %s\n", was_ramping ? "ON" : "OFF");
        }
        if (was_ramping) ramp_extra += 100;     /* +100 us per cycle */
        uint64_t cost = (g_overload ? cost_us * factor : cost_us) + ramp_extra;
        if (was_active && regress_after && ++active_cycles > regress_after)
            cost *= 4;                      /* simulated production-only regression */
        inference_us(cost);

        /* Small sensor noise; garbage mode emits nonsense with low confidence. */
        seed = seed * 1103515245u + 12345u;
        double noise = ((double)((seed >> 16) & 0x7fff) / 32768.0 - 0.5) * 0.1;
        double dist = g_garbage ? 99.0 : fmax(0.0, truth + noise);
        double conf = g_garbage ? 0.1 : 0.95;

        if (sentinel_is_active(&s))         /* shadows do the work, publish nothing */
            world_publish_detection(world, dist, conf, t_capture, frame);
        frame++;
        sentinel_heartbeat(&s);
    }
}
