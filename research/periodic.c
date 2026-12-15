/* Linux twin of SentinelRT's perception workload: 33.3 ms period, ~12 ms CPU per cycle,
 * absolute-time releases, skip-on-overrun; prints p50/p99/max response and misses.
 *   periodic <seconds> [fifo_prio]          (pin with taskset) */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
static long long now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000LL + t.tv_nsec; }
static long long cpu_now(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec * 1000000000LL + t.tv_nsec; }
static int cmp(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return (x > y) - (x < y); }
int main(int argc, char **argv) {
    double secs = argc > 1 ? atof(argv[1]) : 15;
    if (argc > 2) { struct sched_param sp = { .sched_priority = atoi(argv[2]) };
        if (sched_setscheduler(0, SCHED_FIFO, &sp)) perror("sched_setscheduler"); }
    const long long P = 33333333LL, WORK = 12000000LL;
    /* calibrate a fixed amount of work = 12 ms of CPU *time* (not wall time), so the
     * work per cycle is the same whether or not the core is contended */
    volatile double x = 0; long long t0 = cpu_now(); long iters = 0;
    while (cpu_now() - t0 < WORK) { for (int i = 0; i < 1000; i++) x += sin(x + i); iters++; }
    int n = (int)(secs * 1e9 / P), misses = 0; double *rt = malloc(sizeof(double) * n);
    long long start = now() + P;
    for (int k = 0; k < n; k++) {
        long long rel = start + (long long)k * P;
        struct timespec ts = { rel / 1000000000LL, rel % 1000000000LL };
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        for (long j = 0; j < iters; j++) for (int i = 0; i < 1000; i++) x += sin(x + i);
        rt[k] = (now() - rel) / 1e6; if (rt[k] > P / 1e6) misses++;
    }
    qsort(rt, n, sizeof(double), cmp);
    printf("n=%d p50 %.2f p99 %.2f max %.2f ms misses %d\n", n, rt[n / 2], rt[(int)(n * 0.99)], rt[n - 1], misses);
    return 0;
}
