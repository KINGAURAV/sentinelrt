/*
 * Deadline forecasting: act BEFORE the first deadline miss.
 *
 * Gradual slowdowns (thermal throttling, memory growth, a model drifting on
 * new data) show up as a rising response-time trend long before a deadline
 * is missed. Every 100 ms the supervisor fits a least-squares line to each
 * workload's recent response times, estimates the time until the trend
 * crosses the deadline, and when that is shorter than the warning window:
 *   - logs a "forecast" event and a kernel trace marker, and
 *   - with action=degrade, counts the workload as unhealthy so the system
 *     degrades (fallback controller) before any miss happens.
 * The warning clears when the trend flattens or reverses.
 */
#include <stdlib.h>
#include <string.h>

#include "supervisor.h"

void fc_parse(char *line)
{
    S.fc.enabled = true;
    char *save = NULL;
    for (char *tok = strtok_r(line, " \t\n", &save); tok; tok = strtok_r(NULL, " \t\n", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = tok, *v = eq + 1;
        if      (!strcmp(k, "window_ms"))       S.fc.window_ms = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "warn_ms"))         S.fc.warn_ms = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "min_slope_us_s"))  S.fc.min_slope_us_s = atoi(v);
        else if (!strcmp(k, "action"))          S.fc.degrade = !strcmp(v, "degrade");
    }
}

void fc_update(workload_t *w, uint64_t now)
{
    if (!S.fc.enabled || !w->in_use || !w->alive || w->role != SENTINEL_ROLE_ACTIVE) return;
    double period_s = (double)w->period_ns / 1e9;
    int n = (int)((double)S.fc.window_ms / 1000.0 / period_s);
    if (n > w->rt_n) n = w->rt_n;
    if (n < 20) { w->fc_ttb_ms = -1; return; }

    /* least squares over the last n samples, x = seconds (oldest = 0) */
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (int i = 0; i < n; i++) {
        double x = (double)(n - 1 - i) * period_s;
        double y = (double)w->rt_hist[(w->rt_pos - 1 - i + RT_HIST) % RT_HIST];
        sx += x; sy += y; sxx += x * x; sxy += x * y;
    }
    double den = (double)n * sxx - sx * sx;
    double slope = den != 0 ? ((double)n * sxy - sx * sy) / den : 0;    /* us per second */

    /* current level: max of the last 5 samples (conservative) */
    uint32_t level = 0;
    for (int i = 0; i < 5 && i < n; i++) {
        uint32_t v = w->rt_hist[(w->rt_pos - 1 - i + RT_HIST) % RT_HIST];
        if (v > level) level = v;
    }
    int64_t headroom = (int64_t)(w->deadline_ns / 1000) - (int64_t)level;
    w->fc_slope_us_s = (int32_t)slope;
    w->fc_headroom_us = (int32_t)headroom;
    w->fc_ttb_ms = (slope >= S.fc.min_slope_us_s && headroom > 0)
                 ? (int32_t)((double)headroom / slope * 1000.0) : -1;

    bool predict = w->fc_ttb_ms >= 0 && (uint32_t)w->fc_ttb_ms <= S.fc.warn_ms;
    if (predict && !w->fc_warned) {
        w->fc_warned = true;
        w->fc_warn_t_ns = now;
        logf_json("\"ev\":\"forecast\",\"w\":\"%s\",\"ttb_ms\":%d,\"slope_us_s\":%d,\"headroom_us\":%d,"
                  "\"level_us\":%u,\"deadline_us\":%llu,\"action\":\"%s\"", w->name, w->fc_ttb_ms,
                  w->fc_slope_us_s, w->fc_headroom_us, level, (unsigned long long)(w->deadline_ns / 1000),
                  S.fc.degrade ? "degrade" : "warn");
        sentinel_trace(SENTINEL_TRACE_MISS, "%s FORECAST breach in %d ms", w->name, w->fc_ttb_ms);
        printf("supervisor: FORECAST %s will miss its deadline in %.1f s (trend +%.1f ms/s)\n",
               w->name, w->fc_ttb_ms / 1000.0, w->fc_slope_us_s / 1000.0);
        log_flush();
    } else if (w->fc_warned && (slope < S.fc.min_slope_us_s / 2.0 || headroom <= 0) &&
               w->miss_count == 0 && headroom > 0) {
        w->fc_warned = false;
        logf_json("\"ev\":\"forecast_clear\",\"w\":\"%s\",\"slope_us_s\":%d,\"headroom_us\":%d",
                  w->name, w->fc_slope_us_s, w->fc_headroom_us);
    }
}
