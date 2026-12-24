#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../dp/dp_center.h"
#define DT (1 / 120.0)
static void look(double *R, double yaw, double el) {   /* columns right, gaze, up; +Y up, heading = atan2(x, z) */
    double cy = cos(yaw), sy = sin(yaw), ce = cos(el), se = sin(el);
    double r[3] = {-cy, 0, sy}, g[3] = {sy * ce, se, cy * ce}, u[3] = {-sy * se, ce, -cy * se};
    for (int i = 0; i < 3; i++) { R[i * 3] = r[i]; R[i * 3 + 1] = g[i]; R[i * 3 + 2] = u[i]; }
}
static double off(const double *R, const double *Q) { return remainder(center_heading(R) - center_heading(Q), 2 * M_PI) / CD; }
int main(void) {
    double R[9], Q[9], P[9];
    for (int m = 0; m < 2; m++) {
        const struct center_cfg *c = &k_center[m];
        struct center s = {0};
        /* glide: 45 deg, no start or stop jerk, arrives, never overshoots */
        look(Q, 0, .1); look(R, 45 * CD, .1); center_glide_start(&s, R, Q, c->glide);
        double tv = 0, pv = 0, vm = 0, am = 0, t = 0, last = 45;
        while (s.gliding) { center_glide(&s, R, Q, DT); double o = off(R, Q), v = (last - o) / DT; if (fabs(v - pv) / DT > am) am = fabs(v - pv) / DT; if (v > vm) { vm = v; tv = t; } assert(o < last + 1e-4 && o > -1e-4); pv = v; last = o; t += DT; }
        printf("mode %d glide 45 deg: %.2f s, top %.0f deg/s, end speed %.2f deg/s, top accel %.0f deg/s2 (old glide: 45/0.16 = 281 deg/s at once)\n", m + 1, t, vm, pv, am);
        assert(fabs(off(R, Q)) < .01 && pv < 1 && t < (m ? 1.3 : 1.6) && vm < (m ? 85 : 70) && am < (m ? 420 : 250));
        assert(tv < t * .45);           /* brakes longer than it starts */
        /* sitting 6 deg aside with ordinary small head turns: comes to the middle, slowly */
        center_reset(&s); look(Q, 0, 0); double top = 0, still = 0; double at = -1;
        for (int i = 0; i < 240 * 120; i++) { double x = i * DT, y = 6 + 3 * sin(x * .8) + 1.5 * sin(x * 2.1); look(R, y * CD, .2 * sin(x * .3)); double d = fabs(center_drift(&s, c, R, Q, DT)) / DT / CD; if (d > top) top = d; if (at < 0 && fabs(center_heading(Q) / CD - 6) < 1.5) at = x; }
        printf("mode %d 6 deg aside: centred within 1.5 deg after %.0f s, screen at most %.2f deg/s\n", m + 1, at, top);
        assert(at > 0 && at < (m ? 60 : 120) && top <= c->vmax / CD + 1e-9);
        /* the same without any head motion: practically stands */
        center_reset(&s); look(Q, 0, 0); look(R, 6 * CD, 0);
        for (int i = 0; i < 120 * 120; i++) { double d = fabs(center_drift(&s, c, R, Q, DT)) / DT / CD; if (d > still) still = d; }
        assert(still <= c->still / CD + 1e-9);
        /* centred viewer: the screen does not move at all; looks at the phone do not count */
        center_reset(&s); look(Q, 0, 0); memcpy(P, Q, sizeof P);
        for (int i = 0; i < 300 * 120; i++) { double x = i * DT; look(R, (3 * sin(x * .8) + (fmod(x, 30) > 24 ? 30 : 0)) * CD, 0); center_drift(&s, c, R, Q, DT); }
        printf("mode %d centred for 5 min with looks aside: screen moved %.2f deg\n", m + 1, fabs(off(Q, P))); assert(fabs(off(Q, P)) < 3);
    }
    /* orthogonal after a long run, and lying down does nothing */
    double e = 0; for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) { double d = 0; for (int k = 0; k < 3; k++) d += Q[k*3+i] * Q[k*3+j]; e += fabs(d - (i == j)); }
    struct center s = {0}; look(Q, 0, 1.3); look(R, .2, 1.3); memcpy(P, Q, sizeof P); for (int i = 0; i < 9999; i++) center_drift(&s, k_center, R, Q, DT);
    printf("orthogonality error %.1e\n", e); assert(e < 1e-6 && !memcmp(P, Q, sizeof P));
    { const struct center_cfg *c = k_center; double w = 22 * CD, h = 12.5 * CD;
      assert(center_hold(c, 0, 0, w, h) == 0 && center_hold(c, 14 * CD, 12 * CD, w, h) == 0);
      assert(center_hold(c, 22 * CD, 12 * CD, w, h) == 12);             /* reading in a corner */
      assert(center_hold(c, 30 * CD, 0, w, h) == 3);
      assert(fabs(center_hold(c, 45 * CD, 0, w, h) - .775) < .01 && fabs(center_hold(c, 80 * CD, 0, w, h) - .5) < 1e-9);
      assert(center_hold(c, 10 * CD, 40 * CD, w, h) == 1.8 && center_hold(c, 50 * CD, 40 * CD, w, h) == 1.8);     /* a phone */
      assert(center_hold(c, 45 * CD, 0, 44 * CD, h) == 12); }           /* the end of a 32:9 screen */
    { const struct center_cfg *c = k_center; double w = 22 * CD, h = 12.5 * CD;    /* head far aside and a little down */
      for (int a = 60; a <= 150; a += 5) assert(center_hold_gaze(c, sin(a * CD) * cos(10 * CD), -sin(10 * CD), cos(a * CD) * cos(10 * CD), w, h) <= .7);
      double p = 0; for (int i = 0; i < 5 * 120; i++) p += DT / center_hold(c, 22 * CD, 0, w, h);      /* 5 s in a corner */
      int n = 0; while (p < 1) { p += DT / center_hold(c, 28 * CD, 0, w, h); n++; } assert(n * DT > 1.5); }
    puts("dp_center ok"); return 0;
}
