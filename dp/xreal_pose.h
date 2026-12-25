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
    /* 1 kHz accelerometer temple-tap gestures (appended, backwards-compatible) */
    volatile uint32_t tap_seq;   /* increments on each 2x/3x gesture */
    volatile uint32_t tap_count; /* 2 or 3 */
    volatile uint32_t tap_side;  /* 'R' (right temple) or 'L' (left temple) */
    volatile float    tap_peak;  /* peak high-pass accel (m/s^2) */
    volatile float    tap_hx;    /* signed leading-edge hp_x (m/s^2) */
    /* Every single accepted tap at once (KOReader turns pages with it); the series above
     * is known only 520 ms after its last tap. 0 = no tap yet, or an older phost. */
    volatile uint32_t hit_seq;
    volatile uint32_t hit_side;  /* 'R' or 'L' */
};
