/* Visual-inertial yaw drift compensation shared between xreal_als --daemon and dpgdc.
 * Path: /dev/shm/xreal_vis_drift (4096 bytes)
 *
 * v2 ("VIS2"): adds accept_mono_ns. The magic changed on purpose, so an old dpgdc
 * ignores a new daemon and a new dpgdc ignores an old one instead of mixing them. */
#pragma once
#include <stdint.h>

#define XREAL_VIS_DRIFT_SHM "/dev/shm/xreal_vis_drift"
#define XREAL_VIS_DRIFT_MAGIC 0x56495332u /* "VIS2" */

struct xreal_vis_drift_shm {
    volatile uint32_t seq;            /* odd while writing */
    volatile uint32_t magic;          /* XREAL_VIS_DRIFT_MAGIC */
    volatile uint32_t valid;          /* 1 once at least one visual match was accepted */
    volatile uint32_t updates;        /* total accepted visual updates */
    volatile uint64_t mono_ns;        /* CLOCK_MONOTONIC of the last probe (accepted or not) */
    volatile double   yaw_bias_rate;  /* estimated gyro yaw drift rate (rad/s) to subtract */
    volatile double   yaw_err_accum;  /* accumulated residual yaw drift (rad) to subtract in Anchor */
    volatile float    last_zncc;      /* last ZNCC confidence (0..1) */
    volatile float    last_grad;      /* last spatial contrast metric */
    volatile float    last_dx_px;     /* last measured horizontal shift at 160x90 */
    volatile float    last_dy_px;     /* last measured vertical shift at 160x90 */
    volatile uint64_t accept_mono_ns; /* CLOCK_MONOTONIC of the last ACCEPTED update (staleness) */
    volatile uint32_t last_reject;    /* reason code of the last probe, see VIS_R_* in xreal_als.c */
    volatile uint32_t reserved;
};
