/* Watching while lying down (lying_mode, default on). Pure maths, see tests/dp_lying.c.
 * The pose is known from gravity: the gaze points well above the horizon (on the back) or the
 * head is tipped over (on the side). Then the anchored screen must neither hang where the
 * viewer used to sit nor jump away because of a look at a phone or a laptop at the feet. */
#pragma once
#include <math.h>
struct lying { int on; double t, y0; int have_y; unsigned epoch; };
#define LYING_IN_S 1.5
#define LYING_OUT_S 8.0         /* gaze low, but nothing says the head went up: maybe just a look */
#define LYING_UP_S 0.7          /* the head rose by LYING_RISE_M: sitting up */
#define LYING_RISE_M 0.20
/* gaze_up, right_up: vertical part of the gaze and of the head's right axis (-1..1);
 * y: height of the head in metres, y_ok = 0 when the camera tracking has none.
 * Returns 1 when the state has just changed: bring the screen in front of the eyes. */
static inline int lying_step(struct lying *s, double gaze_up, double right_up, double y, int y_ok, unsigned epoch, double dt) {
    double g = fabs(gaze_up), r = fabs(right_up);
    int in = gaze_up > 0.574 || r > 0.60, out = g < 0.42 && r < 0.42;    /* 35 deg up / 37 deg over; 25 deg */
    if (!y_ok || epoch != s->epoch) s->have_y = 0;
    s->epoch = epoch;
    if (!s->on) {
        s->have_y = 0;
        s->t = in ? s->t + dt : 0;
        if (s->t < LYING_IN_S) return 0;
        s->on = 1; s->t = 0;
        return 1;
    }
    if (in && y_ok) {           /* slow average of the height while watching */
        if (!s->have_y) { s->y0 = y; s->have_y = 1; }
        else s->y0 += (y - s->y0) * (1 - exp(-dt / 5));
    }
    s->t = out ? s->t + dt : 0;
    if (s->t < (s->have_y && y - s->y0 > LYING_RISE_M ? LYING_UP_S : LYING_OUT_S)) return 0;
    s->on = 0; s->t = 0; s->have_y = 0;
    return 1;
}
/* How long the gaze (radians off the middle, v < 0 = towards the feet) must rest before the
 * screen moves there; 0 = it is fine where it is. ext: extra reach of a wide or tall screen. */
static inline double lying_hold(double h, double v, double ext_h, double ext_v) {
    const double d = M_PI / 180;
    if (v < -25 * d - ext_v) return 20;                                 /* phone, laptop */
    if (fabs(h) > 25 * d + ext_h || fabs(v) > 18 * d + ext_v) return 5; /* turned over, slid down */
    return 0;
}
