/*
 * cpu_hog: interference generator. Spins N threads at a given priority,
 * optionally restricted to a runmask. Used to show what isolation buys you:
 *
 *   cpu_hog -t 4 -p 57            # hog ABOVE control (54), below supervisor (60), all cores
 *   cpu_hog -t 4 -p 57 -m 0xE     # same hog, but kept off core 0
 *   cpu_hog -t 4 -p 30 -d 10      # run for 10 s then exit
 *
 * Usage: cpu_hog [-t threads] [-p prio] [-m runmask] [-d seconds]
 */
#include <getopt.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "../common/sentinel.h"

static int g_prio = 30;
static uint32_t g_mask = 0;

/* QNX 8.0 only accepts single-CPU runmasks (or all CPUs), so thread i is
 * pinned to the i-th CPU in g_mask, round-robin. 0 = no pinning. */
static uint32_t nth_cpu_bit(uint32_t mask, int i)
{
    int n = __builtin_popcount(mask);
    if (n == 0) return 0;
    int want = i % n;
    for (int c = 0; c < 32; c++)
        if (mask >> c & 1u) { if (want-- == 0) return 1u << c; }
    return 0;
}

static void *spin(void *arg)
{
    int idx = (int)(intptr_t)arg;
    sentinel_apply_sched(g_prio, nth_cpu_bit(g_mask, idx));
    volatile unsigned long x = 0;
    for (;;) x++;
    return NULL;
}

int main(int argc, char **argv)
{
    int threads = 4, secs = 0, opt;
    while ((opt = getopt(argc, argv, "t:p:m:d:")) != -1) {
        switch (opt) {
        case 't': threads = atoi(optarg); break;
        case 'p': g_prio = atoi(optarg); break;
        case 'm': g_mask = (uint32_t)strtoul(optarg, NULL, 0); break;
        case 'd': secs = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-t threads] [-p prio] [-m runmask] [-d seconds]\n", argv[0]);
            return 2;
        }
    }
    printf("cpu_hog: %d threads at prio %d runmask 0x%x%s\n", threads, g_prio, g_mask,
           g_mask ? "" : " (all cores)");
    sentinel_trace(SENTINEL_TRACE_FAULT, "cpu_hog start t=%d p=%d m=0x%x", threads, g_prio, g_mask);

    /* Keep the main thread above the spinners so it can still exit on time. */
    sentinel_apply_sched(g_prio + 1 < 255 ? g_prio + 1 : g_prio, 0);
    for (int i = 0; i < threads; i++) {
        pthread_t t;
        pthread_create(&t, NULL, spin, (void *)(intptr_t)i);
    }
    if (secs > 0) {
        sleep((unsigned)secs);
        sentinel_trace(SENTINEL_TRACE_FAULT, "cpu_hog stop");
        return 0;
    }
    for (;;) pause();
}
