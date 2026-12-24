/* Wide / tall DP screen, mini screen in a corner, blue light filter. Pure maths, see tests/dp_wide.c.
 * The GDC takes the whole wide frame: libmpi_gdc allows 1..7680 for its input width and height. */
#pragma once
#include <math.h>
/* /tmp/dp_wide (gone after a reboot, like the EDID it goes with):
 * 0 off, 1 = 2560x1080 (EDID 41), 2 = 3840x1080 (EDID 5), 3 = 1920x2160 (EDID 80) */
static inline int wide_is(int mode, unsigned w, unsigned h) {
    return mode > 0 && ((w > 1920 && h == 1080) || (w == 1920 && h > 1080));
}
/* The anchored screen is drawn upright and unscaled wherever it is looked at. (x, y) is the
 * point of a FLAT screen under the gaze, m = source pixels per radian. Bend the screen round
 * the viewer along its long side (stock plane_mode 1): equal turns = equal steps, so the ends
 * of a wide screen are as easy to reach and as large as its middle. */
static inline void wide_bend(double cx, double cy, double m, int tall, double *x, double *y) {
    double *a = tall ? y : x, *b = tall ? x : y, ca = tall ? cy : cx, cb = tall ? cx : cy;
    double t = atan((*a - ca) / m);
    *a = ca + m * t;
    *b = cb + (*b - cb) * cos(t);
}
/* Mini screen: the whole 1920x1080 source in an upper corner, still in front of the eyes.
 * Stock numbers: 0.45 of the diagonal, 40 px from the edges. corner 1 = left, 2 = right. */
#define MINI_K 0.45
#define MINI_MARGIN 40.0
static inline void mini_T(int corner, double T[9]) {
    double iz = 1.0 / MINI_K, x0 = corner == 2 ? 1920 - MINI_MARGIN - 1920 * MINI_K : MINI_MARGIN;
    T[0] = iz; T[1] = 0; T[2] = -x0 * iz;
    T[3] = 0; T[4] = iz; T[5] = -MINI_MARGIN * iz;
    T[6] = 0; T[7] = 0; T[8] = 1;
}
/* night_filter=0..4: white point offsets of the stock blue_light_filter_level_list_1..4 at
 * their 6500 K row (pilot_default_config_rog.json), on top of the factory white of each eye.
 * It only ever makes the picture warmer: a profile that is warmer already stays. */
enum { NIGHT_LEVELS = 5 };
static inline void night_ct(int level, int *ct1, int *ct2) {
    static const int k[NIGHT_LEVELS][2] = {{0, 0}, {9, 9}, {20, 19}, {32, 23}, {49, 45}};
    if (level < 1 || level >= NIGHT_LEVELS) return;
    if (*ct1 < k[level][0]) *ct1 = k[level][0];
    if (*ct2 < k[level][1]) *ct2 = k[level][1];
}
