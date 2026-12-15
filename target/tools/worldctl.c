/*
 * worldctl: inspect or change the simulated world (demo / test tool).
 *
 *   worldctl show
 *   worldctl human <meters-ahead>   place a person this far ahead of the robot
 *   worldctl human off
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../common/world.h"

int main(int argc, char **argv)
{
    world_t *w = world_map(0);
    if (!w) return 1;
    if (argc >= 3 && !strcmp(argv[1], "human")) {
        if (!strcmp(argv[2], "off")) atomic_store(&w->human_pos_m, -1.0);
        else atomic_store(&w->human_pos_m, atomic_load(&w->robot_pos_m) + atof(argv[2]));
    } else if (argc < 2 || strcmp(argv[1], "show") != 0) {
        fprintf(stderr, "usage: %s show | human <meters-ahead> | human off\n", argv[0]);
        return 2;
    }
    double h = atomic_load(&w->human_pos_m), p = atomic_load(&w->robot_pos_m);
    char human[32] = "none";
    if (h >= 0) snprintf(human, sizeof human, "%.2f m ahead", h - p);
    printf("robot %.2f m @ %.2f m/s | obstacle %.2f m ahead | human %s | collisions %llu\n", p,
           atomic_load(&w->robot_speed_mps), atomic_load(&w->obstacle_pos_m) - p, human,
           (unsigned long long)atomic_load(&w->collisions));
    return 0;
}
