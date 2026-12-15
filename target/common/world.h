/*
 * Shared-memory "world" for the warehouse-robot demo.
 *
 * control_loop writes the robot state; perception reads it, "infers" the
 * distance to the next obstacle, and publishes a timestamped detection.
 * The detection is published with a sequence lock so the control loop never
 * reads a torn value, and it carries a timestamp so stale AI output is
 * rejected instead of silently used.
 */
#ifndef SENTINEL_WORLD_H
#define SENTINEL_WORLD_H

#include <fcntl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

#define WORLD_SHM_NAME "/sentinel_world"

typedef struct {
    /* written by control_loop */
    _Atomic double   robot_pos_m;
    _Atomic double   robot_speed_mps;
    _Atomic double   obstacle_pos_m;   /* ground truth, moves when "picked up" */
    _Atomic double   human_pos_m;      /* ground truth, < 0 = no human (worldctl) */
    _Atomic uint64_t collisions;       /* counted by the safety gate           */
    _Atomic double   gate_proposed;    /* last policy proposal seen by the gate */
    _Atomic double   gate_allowed;     /* what the gate allowed                 */
    _Atomic uint32_t gate_rules;       /* GATE_RULE_* binding this cycle        */

    /* written by perception, seqlock-protected */
    _Atomic uint32_t det_seq;          /* odd = write in progress */
    double           det_distance_m;
    double           det_confidence;
    uint64_t         det_t_ns;         /* time the frame was captured */
    uint64_t         det_frame;
} world_t;

static inline world_t *world_map(int create)
{
    int fd = shm_open(WORLD_SHM_NAME, O_RDWR | (create ? O_CREAT : 0), 0666);
    if (fd == -1) { perror("shm_open " WORLD_SHM_NAME); return NULL; }
    if (create && ftruncate(fd, sizeof(world_t)) == -1) { perror("ftruncate"); close(fd); return NULL; }
    void *p = mmap(NULL, sizeof(world_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { perror("mmap"); return NULL; }
    return (world_t *)p;
}

static inline void world_publish_detection(world_t *w, double dist, double conf,
                                           uint64_t t_ns, uint64_t frame)
{
    uint32_t s = atomic_load_explicit(&w->det_seq, memory_order_relaxed);
    atomic_store_explicit(&w->det_seq, s + 1, memory_order_release);   /* odd */
    atomic_thread_fence(memory_order_release);
    w->det_distance_m = dist;
    w->det_confidence = conf;
    w->det_t_ns = t_ns;
    w->det_frame = frame;
    atomic_store_explicit(&w->det_seq, s + 2, memory_order_release);   /* even */
}

/* Returns 1 on a consistent read, 0 if no detection has been published. */
static inline int world_read_detection(world_t *w, double *dist, double *conf,
                                       uint64_t *t_ns, uint64_t *frame)
{
    for (int tries = 0; tries < 8; tries++) {
        uint32_t s1 = atomic_load_explicit(&w->det_seq, memory_order_acquire);
        if (s1 & 1u) continue;
        double d = w->det_distance_m, c = w->det_confidence;
        uint64_t t = w->det_t_ns, f = w->det_frame;
        atomic_thread_fence(memory_order_acquire);
        uint32_t s2 = atomic_load_explicit(&w->det_seq, memory_order_acquire);
        if (s1 == s2) {
            if (s1 == 0) return 0;
            *dist = d; *conf = c; *t_ns = t; *frame = f;
            return 1;
        }
    }
    return 0;
}

#endif /* SENTINEL_WORLD_H */
