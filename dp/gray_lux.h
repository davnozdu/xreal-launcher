/* Light level from the gray tracking frames: /dev/shm/xreal_graylux, written by sixd while
 * it holds the camera, read by xreal_als instead of its own probe. Scale = xreal_als lux. */
#pragma once
#include <stdint.h>
#define GRAY_LUX_MAGIC 0x584c5247u
#define GRAY_LUX_K 1.25         /* lit room: (52-15)/(8 ms x 3) against 1.35..2.7 of the probe */
#define GRAY_BLACK 15.0
struct gray_lux { uint32_t magic, pad; volatile uint64_t mono_ns; volatile float lux, mean, exp_ms, gain; };
/* mean luma over the frame + its own exposure, fed 6 times a second. The camera drops in single
 * frames with another exposure: the median of three readings throws them out, and a real change
 * of the light is through in about a second. */
struct gray_state { double r[3], out; int n; };
static inline double gray_lux_step(struct gray_state *s, double mean, double exp_ms, double gain) {
    if (!(exp_ms > 0.01) || !(gain > 0.1)) return s->out;
    double y = mean - GRAY_BLACK; if (y < 0.05) y = 0.05;
    s->r[s->n++ % 3] = GRAY_LUX_K * y / (exp_ms * gain);
    if (s->n < 3) return s->out = s->r[0];
    double a = s->r[0], b = s->r[1], c = s->r[2];
    double m = a > b ? (b > c ? b : a > c ? c : a) : (a > c ? a : b > c ? c : b);
    if (s->n > 3000000) s->n = 3;
    return s->out += (m - s->out) * 0.5;
}
