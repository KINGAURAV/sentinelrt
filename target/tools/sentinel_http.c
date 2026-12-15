/*
 * sentinel-http: the robot's local HTTP API and Mission Control web console.
 *
 * A separate, low-priority process. Supervisor state comes ONLY through the
 * /dev/sentinel resource manager; the simulated world (robot, obstacle,
 * person, gate decision) is read from its shared memory. It never touches
 * real-time paths.
 *
 *   GET  /                                    Mission Control web console
 *   GET  /status                              live JSON (from /dev/sentinel/status)
 *   GET  /world                               robot / obstacle / person / gate decision
 *   GET  /events?since=<offset>               new non-heartbeat log events
 *   GET  /health                              200 "ok" if the supervisor answers
 *   POST /swap?workload=perception&version=v2  request an on-robot rollout (202)
 *   POST /rollback?workload=perception         roll back during the watch window
 *   POST /abort                                abort a rollout before promotion
 *   POST /fault?name=<fault>                   demo fault injection:
 *        hallucinate | person | overload | crash | ramp | freeze | hog | hog_all
 *
 * Usage: sentinel-http [-p port] [-d /dev/sentinel] [-w web_dir] [-l log] [-b bin_dir] [-P prio]
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../common/world.h"

extern char **environ;

static const char *g_dev = "/dev/sentinel";
static const char *g_web = "/tmp/sentinel/web";
static const char *g_log = "/tmp/sentinel/events.jsonl";
static const char *g_bin = "/tmp/sentinel/bin";
static world_t *g_world;

/* fault toggles we know about (for the console's button states) */
static int f_halluc, f_overload, f_ramp;

#define BODY_MAX (128 * 1024)
static char g_body[BODY_MAX];

static void reply_n(int fd, int code, const char *reason, const char *ctype, const char *body, size_t blen)
{
    char hdr[256];
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.0 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                     code, reason, ctype, blen);
    if (write(fd, hdr, (size_t)n) < 0) return;
    size_t off = 0;
    while (off < blen) {
        ssize_t w = write(fd, body + off, blen - off);
        if (w <= 0) return;
        off += (size_t)w;
    }
}

static void reply(int fd, int code, const char *reason, const char *ctype, const char *body)
{
    reply_n(fd, code, reason, ctype, body, body ? strlen(body) : 0);
}

static int read_status(char *buf, size_t len)
{
    char path[128];
    snprintf(path, sizeof path, "%s/status", g_dev);
    int fd = open(path, O_RDONLY);
    if (fd == -1) return -1;
    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = '\0';
    return (int)n;
}

static int write_ctl(const char *cmd)
{
    char path[128];
    snprintf(path, sizeof path, "%s/ctl", g_dev);
    int fd = open(path, O_WRONLY);
    if (fd == -1) return -1;
    ssize_t n = write(fd, cmd, strlen(cmd));
    close(fd);
    return n < 0 ? -1 : 0;
}

/* pid of an active workload, parsed from the status JSON. */
static pid_t workload_pid(const char *name)
{
    char st[8192], key[64];
    if (read_status(st, sizeof st) < 0) return 0;
    snprintf(key, sizeof key, "{\"name\":\"%s\",\"pid\":", name);
    char *p = strstr(st, key);
    return p ? (pid_t)atoi(p + strlen(key)) : 0;
}

/* Value of `key` in a query string; only [A-Za-z0-9_.-] accepted. */
static int qparam(const char *query, const char *key, char *out, size_t outlen)
{
    size_t klen = strlen(key);
    for (const char *p = query; p && *p; ) {
        if (!strncmp(p, key, klen) && p[klen] == '=') {
            p += klen + 1;
            size_t i = 0;
            while (*p && *p != '&' && i + 1 < outlen) {
                char c = *p++;
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                      c == '_' || c == '.' || c == '-'))
                    return -1;
                out[i++] = c;
            }
            out[i] = '\0';
            return i ? 0 : -1;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return -1;
}

/* ---------------------------------------------------------------- routes -- */

static void route_index(int fd)
{
    char path[256];
    snprintf(path, sizeof path, "%s/index.html", g_web);
    FILE *f = fopen(path, "rb");
    if (!f) { reply(fd, 404, "Not Found", "text/plain", "console not deployed\n"); return; }
    size_t n = fread(g_body, 1, BODY_MAX, f);
    fclose(f);
    reply_n(fd, 200, "OK", "text/html; charset=utf-8", g_body, n);
}

static void route_world(int fd)
{
    if (!g_world) g_world = world_map(0);
    if (!g_world) { reply(fd, 503, "Service Unavailable", "application/json", "{\"error\":\"no world\"}\n"); return; }
    world_t *w = g_world;
    double pos = atomic_load(&w->robot_pos_m), human = atomic_load(&w->human_pos_m);
    double dist = 0, conf = 0;
    uint64_t t_det = 0, frame = 0;
    int have = world_read_detection(w, &dist, &conf, &t_det, &frame);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    snprintf(g_body, BODY_MAX,
             "{\"robot_pos\":%.3f,\"speed\":%.3f,\"obstacle_pos\":%.3f,\"human_pos\":%.3f,"
             "\"collisions\":%llu,\"gate\":{\"proposed\":%.3f,\"allowed\":%.3f,\"rules\":%u},"
             "\"detection\":{\"distance\":%.3f,\"age_ms\":%.1f,\"frame\":%llu},"
             "\"faults\":{\"hallucinate\":%s,\"overload\":%s,\"ramp\":%s,\"person\":%s}}\n",
             pos, atomic_load(&w->robot_speed_mps), atomic_load(&w->obstacle_pos_m), human,
             (unsigned long long)atomic_load(&w->collisions), atomic_load(&w->gate_proposed),
             atomic_load(&w->gate_allowed), atomic_load(&w->gate_rules), have ? dist : -1.0,
             have ? (double)(now - t_det) / 1e6 : -1.0, (unsigned long long)frame,
             f_halluc ? "true" : "false", f_overload ? "true" : "false", f_ramp ? "true" : "false",
             human >= 0 ? "true" : "false");
    reply(fd, 200, "OK", "application/json", g_body);
}

/* Scan [from, to) of the log for complete non-heartbeat lines. Lines are
 * counted; those with index >= skip are appended to g_body (JSON array
 * elements). Returns the offset just after the last complete line. */
static long long scan_log(int lf, long long from, long long to, int skip, int *count,
                          size_t *out, bool *first)
{
    static char buf[64 * 1024 + 1];
    long long pos = from, done = from;
    size_t carry = 0;
    while (pos < to) {
        size_t want = sizeof buf - 1 - carry;
        if ((long long)want > to - pos) want = (size_t)(to - pos);
        lseek(lf, (off_t)pos, SEEK_SET);
        ssize_t n = read(lf, buf + carry, want);
        if (n <= 0) break;
        pos += n;
        size_t len = carry + (size_t)n;
        buf[len] = '\0';
        char *line = buf;
        for (;;) {
            char *nl = memchr(line, '\n', len - (size_t)(line - buf));
            if (!nl) break;
            *nl = '\0';
            if (line[0] == '{' && !strstr(line, "\"ev\":\"hb\"")) {
                if (*count >= skip && *out + (size_t)(nl - line) + 64 < BODY_MAX) {
                    *out += (size_t)snprintf(g_body + *out, BODY_MAX - *out, "%s%s", *first ? "" : ",", line);
                    *first = false;
                }
                (*count)++;
            }
            line = nl + 1;
            done = pos - (long long)(len - (size_t)(line - buf));
        }
        carry = len - (size_t)(line - buf);
        if (carry >= sizeof buf - 1) carry = 0;          /* absurdly long line: drop */
        memmove(buf, line, carry);
    }
    return done;
}

/* New log events since a byte offset, heartbeats filtered out. On the first
 * call (since=0) the whole log is scanned and the last 150 events returned. */
static void route_events(int fd, const char *query)
{
    char v[24] = "0";
    qparam(query, "since", v, sizeof v);
    long long since = atoll(v);
    int lf = open(g_log, O_RDONLY);
    if (lf == -1) { reply(fd, 200, "OK", "application/json", "{\"next\":0,\"events\":[]}\n"); return; }
    struct stat st;
    fstat(lf, &st);
    long long size = (long long)st.st_size;
    if (since > size || since < 0) since = 0;            /* new run: start over */
    if (since == 0 && size > 64 * 1024 * 1024) since = size - 64 * 1024 * 1024;

    int skip = 0, count = 0;
    size_t out = 0;
    bool first = true;
    if (since == 0) {                                     /* pass 1: count events */
        scan_log(lf, 0, size, 1 << 30, &count, &out, &first);
        skip = count > 150 ? count - 150 : 0;
        count = 0;
    }
    out = (size_t)snprintf(g_body, BODY_MAX, "{\"events\":[");
    first = true;
    long long next = scan_log(lf, since, size, skip, &count, &out, &first);
    close(lf);
    snprintf(g_body + out, BODY_MAX - out, "],\"next\":%lld}\n", next);
    reply(fd, 200, "OK", "application/json", g_body);
}

static int spawn_hog(int isolated)
{
    char exe[256];
    snprintf(exe, sizeof exe, "%s/cpu_hog", g_bin);
    char *argv_iso[] = { exe, "-t", "4", "-p", "57", "-m", "0xE", "-d", "8", NULL };
    char *argv_all[] = { exe, "-t", "4", "-p", "57", "-d", "8", NULL };
    pid_t pid;
    return posix_spawn(&pid, exe, NULL, NULL, isolated ? argv_iso : argv_all, environ);
}

static void route_fault(int fd, const char *query)
{
    char name[24];
    if (qparam(query, "name", name, sizeof name)) {
        reply(fd, 400, "Bad Request", "application/json", "{\"error\":\"need name=\"}\n");
        return;
    }
    int rc = -1;
    const char *msg = "";
    if (!strcmp(name, "hallucinate")) {
        pid_t p = workload_pid("control_loop");
        if (p > 0 && kill(p, SIGUSR1) == 0) { f_halluc = !f_halluc; rc = 0; msg = f_halluc ? "on" : "off"; }
    } else if (!strcmp(name, "overload")) {
        pid_t p = workload_pid("perception");
        if (p > 0 && kill(p, SIGUSR1) == 0) { f_overload = !f_overload; rc = 0; msg = f_overload ? "on" : "off"; }
    } else if (!strcmp(name, "ramp")) {
        pid_t p = workload_pid("perception");
        if (p > 0 && kill(p, SIGWINCH) == 0) { f_ramp = !f_ramp; rc = 0; msg = f_ramp ? "on" : "off"; }
    } else if (!strcmp(name, "crash")) {
        pid_t p = workload_pid("perception");
        if (p > 0 && kill(p, SIGUSR2) == 0) { f_overload = f_ramp = 0; rc = 0; msg = "crashed"; }
    } else if (!strcmp(name, "person")) {
        if (!g_world) g_world = world_map(0);
        if (g_world) {
            double h = atomic_load(&g_world->human_pos_m);
            atomic_store(&g_world->human_pos_m, h >= 0 ? -1.0 : atomic_load(&g_world->robot_pos_m) + 1.8);
            rc = 0; msg = h >= 0 ? "off" : "on (1.8 m ahead)";
        }
    } else if (!strcmp(name, "freeze")) {
        pid_t p = workload_pid("control_loop");
        if (p > 0 && kill(p, SIGSTOP) == 0) {            /* policy hangs for 1.5 s */
            usleep(1500000);
            kill(p, SIGCONT);
            rc = 0; msg = "froze 1.5 s";
        }
    } else if (!strcmp(name, "hog")) {
        rc = spawn_hog(1) == 0 ? 0 : -1; msg = "4 threads @57 off core 0 for 8 s";
    } else if (!strcmp(name, "hog_all")) {
        rc = spawn_hog(0) == 0 ? 0 : -1; msg = "4 threads @57 on ALL cores for 8 s";
    } else {
        reply(fd, 400, "Bad Request", "application/json", "{\"error\":\"unknown fault\"}\n");
        return;
    }
    snprintf(g_body, BODY_MAX, "{\"ok\":%s,\"fault\":\"%s\",\"msg\":\"%s\"}\n", rc == 0 ? "true" : "false", name, msg);
    reply(fd, rc == 0 ? 200 : 503, rc == 0 ? "OK" : "Service Unavailable", "application/json", g_body);
}

static void handle(int fd)
{
    char req[2048];
    ssize_t n = read(fd, req, sizeof req - 1);
    if (n <= 0) return;
    req[n] = '\0';

    char method[8], target[256];
    if (sscanf(req, "%7s %255s", method, target) != 2) {
        reply(fd, 400, "Bad Request", "text/plain", "bad request\n");
        return;
    }
    char *query = strchr(target, '?');
    if (query) *query++ = '\0';

    if (!strcmp(method, "GET") && (!strcmp(target, "/") || !strcmp(target, "/index.html"))) {
        route_index(fd);
    } else if (!strcmp(method, "GET") && !strcmp(target, "/status")) {
        if (read_status(g_body, BODY_MAX) < 0)
            reply(fd, 503, "Service Unavailable", "application/json", "{\"error\":\"supervisor not reachable\"}\n");
        else
            reply(fd, 200, "OK", "application/json", g_body);
    } else if (!strcmp(method, "GET") && !strcmp(target, "/world")) {
        route_world(fd);
    } else if (!strcmp(method, "GET") && !strcmp(target, "/events")) {
        route_events(fd, query);
    } else if (!strcmp(method, "GET") && !strcmp(target, "/health")) {
        if (read_status(g_body, BODY_MAX) < 0) reply(fd, 503, "Service Unavailable", "text/plain", "down\n");
        else reply(fd, 200, "OK", "text/plain", "ok\n");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/fault")) {
        route_fault(fd, query);
    } else if (!strcmp(method, "POST") && (!strcmp(target, "/swap") || !strcmp(target, "/rollback") ||
                                           !strcmp(target, "/abort"))) {
        char w[32] = "", v[16] = "", cmd[96];
        if (!strcmp(target, "/swap")) {
            if (qparam(query, "workload", w, sizeof w) || qparam(query, "version", v, sizeof v)) {
                reply(fd, 400, "Bad Request", "application/json",
                      "{\"error\":\"need workload= and version= ([A-Za-z0-9_.-])\"}\n");
                return;
            }
            snprintf(cmd, sizeof cmd, "swap %s %s\n", w, v);
        } else if (!strcmp(target, "/rollback")) {
            if (qparam(query, "workload", w, sizeof w)) {
                reply(fd, 400, "Bad Request", "application/json", "{\"error\":\"need workload=\"}\n");
                return;
            }
            snprintf(cmd, sizeof cmd, "rollback %s\n", w);
        } else {
            snprintf(cmd, sizeof cmd, "abort\n");
        }
        if (write_ctl(cmd) != 0) {
            reply(fd, 503, "Service Unavailable", "application/json", "{\"error\":\"supervisor not reachable\"}\n");
            return;
        }
        cmd[strcspn(cmd, "\n")] = '\0';
        snprintf(g_body, BODY_MAX, "{\"accepted\":true,\"cmd\":\"%s\",\"poll\":\"/status\"}\n", cmd);
        reply(fd, 202, "Accepted", "application/json", g_body);
    } else {
        reply(fd, 404, "Not Found", "application/json",
              "{\"routes\":[\"GET /\",\"GET /status\",\"GET /world\",\"GET /events?since=\",\"GET /health\","
              "\"POST /swap?workload=&version=\",\"POST /rollback?workload=\",\"POST /abort\","
              "\"POST /fault?name=\"]}\n");
    }
}

static void reap(int sig) { (void)sig; while (waitpid(-1, NULL, WNOHANG) > 0) { } }

int main(int argc, char **argv)
{
    int port = 8081, prio = 10, opt;
    while ((opt = getopt(argc, argv, "p:d:w:l:b:P:")) != -1) {
        switch (opt) {
        case 'p': port = atoi(optarg); break;
        case 'd': g_dev = optarg; break;
        case 'w': g_web = optarg; break;
        case 'l': g_log = optarg; break;
        case 'b': g_bin = optarg; break;
        case 'P': prio = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-p port] [-d dev] [-w web_dir] [-l log] [-b bin_dir] [-P prio]\n", argv[0]);
            return 2;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, reap);

    /* Stay out of the way of real-time work. */
    struct sched_param sp = { .sched_priority = prio };
    pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);

    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == -1) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(s, (struct sockaddr *)&a, sizeof a) == -1) { perror("bind"); return 1; }
    if (listen(s, 16) == -1) { perror("listen"); return 1; }
    printf("sentinel-http: Mission Control on :%d (backed by %s)\n", port, g_dev);
    fflush(stdout);

    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c == -1) { if (errno == EINTR) continue; perror("accept"); continue; }
        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        handle(c);
        close(c);
    }
}
