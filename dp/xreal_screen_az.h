/* Where the DP screen is, seen from the head: written by dpgdc on every vsync, read by the
 * audio_service shim so the sound stays at the screen. Only dpgdc knows the angle: it owns
 * recentering, the follow mode and the drift correction. */
#pragma once
#include <stdint.h>
#define XREAL_SCREEN_AZ_PATH "/dev/shm/xreal_screen_az"
struct xreal_screen_az {
    uint64_t mono_ns;   /* CLOCK_MONOTONIC of the last write, 0 = never */
    float az_deg;       /* + = the screen is to the right of the gaze */
    uint32_t pad;
};
