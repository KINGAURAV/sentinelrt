/*
 * /dev/sentinel: a QNX resource manager exposing the supervisor to other
 * processes with plain file I/O, the interface a fleet agent uses:
 *
 *   cat /dev/sentinel/status                      live JSON health snapshot
 *   echo "swap perception v2" > /dev/sentinel/ctl  request an on-robot rollout
 *   echo "rollback perception" > /dev/sentinel/ctl roll back during the watch window
 *   echo "abort" > /dev/sentinel/ctl               abort a rollout before promotion
 *
 * The resource manager runs on its own thread (dispatch_block/handler). It
 * never touches supervisor state directly: reads copy a snapshot the main
 * thread refreshes every 50 ms, and writes queue the command and wake the
 * main loop with a pulse.
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <sys/resmgr.h>

#include "supervisor.h"

#define QN      8
#define CMD_LEN 160

static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t      io_funcs;
static iofunc_attr_t          attr_status, attr_ctl;

static pthread_mutex_t q_mu = PTHREAD_MUTEX_INITIALIZER;
static char q[QN][CMD_LEN];
static int  qhead, qcount;
static char last_cmd[256] = "";

/* ------------------------------------------------------- status (main) -- */

void status_refresh(void)
{
    char buf[sizeof S.status];
    uint64_t now = sentinel_now_ns();
    int n = snprintf(buf, sizeof buf,
                     "{\"mode\":\"%s\",\"cause\":\"%s\",\"uptime_s\":%.1f,\"workloads\":[",
                     mode_str(S.mode), S.mode_cause[0] ? S.mode_cause : "startup",
                     (now - S.t_start_ns) / 1e9);
    bool first = true;
    for (int i = 0; i < S.nw && (size_t)n < sizeof buf; i++) {
        const workload_t *w = &S.w[i];
        if (!w->in_use) continue;
        n += snprintf(buf + n, sizeof buf - (size_t)n,
                      "%s{\"name\":\"%s\",\"pid\":%d,\"crit\":\"%s\",\"role\":\"%s\",\"version\":\"%s\","
                      "\"alive\":%s,\"stalled\":%s,\"busy\":%s,\"prio\":%d,\"runmask\":%u,"
                      "\"deadline_us\":%llu,\"cycles\":%llu,\"misses\":%llu,\"window_misses\":%d,"
                      "\"last_rt_us\":%u,\"p99_us\":%u,\"restarts\":%d,"
                      "\"forecast\":{\"slope_us_s\":%d,\"headroom_us\":%d,\"ttb_ms\":%d,\"warn\":%s}}",
                      first ? "" : ",", w->name, w->alive ? (int)w->pid : 0, crit_str(w->crit),
                      w->role == SENTINEL_ROLE_SHADOW ? "shadow" : "active", w->version,
                      w->alive ? "true" : "false", w->stalled ? "true" : "false",
                      w->busy ? "true" : "false", w->prio, w->runmask,
                      (unsigned long long)(w->deadline_ns / 1000), (unsigned long long)w->cycles,
                      (unsigned long long)w->misses, w->miss_count, w->last_rt_us,
                      rt_p99_us(w, 0), w->restarts, w->fc_slope_us_s, w->fc_headroom_us,
                      w->fc_ttb_ms, w->fc_warned ? "true" : "false");
        first = false;
    }
    if ((size_t)n < sizeof buf) n += snprintf(buf + n, sizeof buf - (size_t)n, "],\"rollout\":");
    if ((size_t)n < sizeof buf) n += ro_status_json(buf + n, sizeof buf - (size_t)n);
    if ((size_t)n < sizeof buf) n += snprintf(buf + n, sizeof buf - (size_t)n,
                                              ",\"last_cmd\":\"%s\"}\n", last_cmd);
    if ((size_t)n >= sizeof buf) n = (int)sizeof buf - 1;

    pthread_mutex_lock(&S.status_mu);
    memcpy(S.status, buf, (size_t)n);
    S.status_len = (size_t)n;
    pthread_mutex_unlock(&S.status_mu);
}

/* ----------------------------------------------------- commands (main) -- */

static void run_command(char *line)
{
    char *save = NULL;
    char *verb = strtok_r(line, " \t\r\n", &save);
    char *a1 = strtok_r(NULL, " \t\r\n", &save);
    char *a2 = strtok_r(NULL, " \t\r\n", &save);
    char why[192] = "";
    int rc = -1;

    if (!verb) return;
    if (!strcmp(verb, "swap") && a1 && a2)          rc = ro_request(a1, a2, why, sizeof why);
    else if (!strcmp(verb, "rollback") && a1)        rc = ro_manual_rollback(a1, why, sizeof why);
    else if (!strcmp(verb, "abort"))                 { ro_abort("aborted by operator"); rc = 0;
                                                       snprintf(why, sizeof why, "abort requested"); }
    else snprintf(why, sizeof why, "usage: swap <workload> <version> | rollback <workload> | abort");

    snprintf(last_cmd, sizeof last_cmd, "%s %s %s -> %s: %s", verb, a1 ? a1 : "", a2 ? a2 : "",
             rc == 0 ? "ok" : "error", why);
    for (char *p = last_cmd; *p; p++) if (*p == '"' || *p == '\\') *p = '\'';
    logf_json("\"ev\":\"cmd\",\"cmd\":\"%s %s %s\",\"ok\":%d,\"msg\":\"%s\"", verb, a1 ? a1 : "",
              a2 ? a2 : "", rc == 0, why);
    printf("supervisor: cmd '%s %s %s' -> %s (%s)\n", verb, a1 ? a1 : "", a2 ? a2 : "",
           rc == 0 ? "ok" : "error", why);
    log_flush();
}

void devctl_handle_commands(void)
{
    for (;;) {
        char line[CMD_LEN];
        pthread_mutex_lock(&q_mu);
        if (qcount == 0) { pthread_mutex_unlock(&q_mu); break; }
        memcpy(line, q[qhead], CMD_LEN);
        qhead = (qhead + 1) % QN;
        qcount--;
        pthread_mutex_unlock(&q_mu);
        run_command(line);
    }
    status_refresh();
}

/* ---------------------------------------------- resource manager thread -- */

/* RESMGR_OCB_T defaults to void in <sys/resmgr.h>; we use the standard
 * iofunc OCB, so cast once at the top of each handler. */
static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *vocb)
{
    iofunc_ocb_t *ocb = (iofunc_ocb_t *)vocb;
    int st = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    if (ocb->attr != &attr_status) return EBADF;

    char buf[sizeof S.status];
    pthread_mutex_lock(&S.status_mu);
    size_t len = S.status_len;
    memcpy(buf, S.status, len);
    pthread_mutex_unlock(&S.status_mu);

    size_t off = (size_t)ocb->offset;
    size_t n = off < len ? len - off : 0;
    if (n > msg->i.nbytes) n = msg->i.nbytes;
    ocb->offset += (off_t)n;
    if (n) ocb->attr->flags |= IOFUNC_ATTR_ATIME;
    _IO_SET_READ_NBYTES(ctp, n);
    MsgReply(ctp->rcvid, (long)n, n ? buf + off : buf, n);
    return _RESMGR_NOREPLY;
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *vocb)
{
    iofunc_ocb_t *ocb = (iofunc_ocb_t *)vocb;
    int st = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    if (ocb->attr != &attr_ctl) return EBADF;

    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    char buf[CMD_LEN];
    size_t take = nbytes < CMD_LEN - 1 ? nbytes : CMD_LEN - 1;
    if (resmgr_msgread(ctp, buf, take, sizeof msg->i) == -1) return errno;
    buf[take] = '\0';

    pthread_mutex_lock(&q_mu);
    bool full = qcount == QN;
    if (!full) {
        memcpy(q[(qhead + qcount) % QN], buf, CMD_LEN);
        qcount++;
    }
    pthread_mutex_unlock(&q_mu);
    if (full) return EAGAIN;
    MsgSendPulse(S.self_coid, S.prio, SENTINEL_PULSE_CMD, 0);

    _IO_SET_WRITE_NBYTES(ctp, nbytes);
    ocb->attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
    return EOK;
}

static void *devctl_thread(void *arg)
{
    dispatch_t *dpp = arg;
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (!ctp) { perror("devctl: dispatch_context_alloc"); return NULL; }
    for (;;) {
        dispatch_context_t *c = dispatch_block(ctp);
        if (!c) { if (errno == EINTR) continue; perror("devctl: dispatch_block"); continue; }
        ctp = c;
        dispatch_handler(ctp);
    }
    return NULL;
}

int devctl_start(const char *path)
{
    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("devctl: dispatch_create"); return -1; }

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = io_read;
    io_funcs.write = io_write;
    iofunc_attr_init(&attr_status, S_IFREG | 0444, NULL, NULL);
    iofunc_attr_init(&attr_ctl, S_IFREG | 0220, NULL, NULL);
    attr_status.nbytes = sizeof S.status;

    resmgr_attr_t ra;
    memset(&ra, 0, sizeof ra);
    ra.nparts_max = 1;
    ra.msg_max_size = 2048;

    char p_status[96], p_ctl[96];
    snprintf(p_status, sizeof p_status, "%s/status", path);
    snprintf(p_ctl, sizeof p_ctl, "%s/ctl", path);
    if (resmgr_attach(dpp, &ra, p_status, _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &attr_status) == -1 ||
        resmgr_attach(dpp, &ra, p_ctl, _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &attr_ctl) == -1) {
        perror("devctl: resmgr_attach");
        return -1;
    }

    /* Low base priority: requests are served at the client's priority anyway
     * (QNX message-driven priority inheritance). */
    pthread_attr_t pa;
    struct sched_param sp = { .sched_priority = 10 };
    pthread_attr_init(&pa);
    pthread_attr_setinheritsched(&pa, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&pa, SCHED_RR);
    pthread_attr_setschedparam(&pa, &sp);
    pthread_attr_setdetachstate(&pa, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    if (pthread_create(&t, &pa, devctl_thread, dpp) != 0) { perror("devctl: thread"); return -1; }

    logf_json("\"ev\":\"devctl\",\"path\":\"%s\"", path);
    printf("supervisor: serving %s and %s\n", p_status, p_ctl);
    return 0;
}
