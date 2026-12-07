/* shared pose from phost (stock libnr_perception 3DoF): /dev/shm/xreal_pose */
#pragma once
#include <stdint.h>
struct xreal_pose_shm {
    volatile uint32_t seq;      /* odd while writing */
    volatile uint32_t valid;
    volatile uint64_t t_ns;     /* pose time (IMU clock) */
    volatile uint64_t mono_ns;  /* CLOCK_MONOTONIC when written */
    volatile float q[4];        /* x y z w, Pilot head frame (X right, Y up, Z back) */
    volatile float pos[3];
    volatile uint64_t packets;
};
