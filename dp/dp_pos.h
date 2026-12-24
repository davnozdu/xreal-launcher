/* Head position from sixd (stock 6dof_lite: gray camera + IMU): /dev/shm/xreal_pos.
 * Only the translation is used, the rotation stays with phost. Pure maths, see tests. */
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>
struct xreal_pos_shm {
    volatile uint32_t seq;      /* odd while writing */
    volatile uint32_t valid;    /* 0 = lost: the reader lets the shift fade out */
    volatile uint32_t epoch;    /* changes when the origin of p changed */
    volatile uint32_t pad;
    volatile uint64_t mono_ns;
    volatile float p[3];        /* metres, phost's world (+Y up) */
};
/* ---- writer: tracker positions into phost's world.
 * The two worlds differ by a slowly drifting turn about the vertical, so the steps are
 * turned one by one instead of the whole position. */
struct pos_track { double p[3], last[3]; int have; };
static inline void pos_qrot(const double q[4], const double v[3], double o[3]) {
    double x = q[0], y = q[1], z = q[2], w = q[3];
    double t[3] = {2 * (y * v[2] - z * v[1]), 2 * (z * v[0] - x * v[2]), 2 * (x * v[1] - y * v[0])};
    o[0] = v[0] + w * t[0] + y * t[2] - z * t[1];
    o[1] = v[1] + w * t[1] + z * t[0] - x * t[2];
    o[2] = v[2] + w * t[2] + x * t[1] - y * t[0];
}
/* 0 = fine, -1 = no head moves like that: the tracker has flown away */
static inline int pos_track_step(struct pos_track *s, const float p6[3], const float q6[4], const float qh[4], double dt) {
    double d[3], n = 0, r = 0;
    for (int i = 0; i < 3; i++) { if (!isfinite(p6[i])) return -1; d[i] = s->have ? p6[i] - s->last[i] : 0; s->last[i] = p6[i]; n += d[i] * d[i]; r += (double)p6[i] * p6[i]; }
    if (!s->have) { s->have = 1; return 0; }
    if (sqrt(n) > 2.5 * (dt > 0.004 ? dt : 0.004) + 0.03 || r > 9.0) return -1;
    double c[4] = {-q6[0], -q6[1], -q6[2], q6[3]}, b[3], o[3], h[4] = {qh[0], qh[1], qh[2], qh[3]};
    pos_qrot(c, d, b); pos_qrot(h, b, o);
    for (int i = 0; i < 3; i++) s->p[i] += o[i];
    return 0;
}
/* ---- reader: shift from the reference point, no jumps on loss, restart or recenter */
#define POS_REF_TAU_S 30.0
struct pos_view { double ref[3], e[3]; uint32_t epoch; int have; };
static inline void pos_view_step(struct pos_view *v, const float p[3], int ok, uint32_t epoch, int recenter, double dt) {
    if (dt <= 0 || dt > 0.1) dt = 1.0 / 120;
    if (!ok) { v->have = 0; double k = exp(-dt / 0.8); for (int i = 0; i < 3; i++) v->e[i] *= k; return; }
    if (!v->have || epoch != v->epoch) { for (int i = 0; i < 3; i++) v->ref[i] = p[i] - v->e[i]; v->have = 1; v->epoch = epoch; }
    if (recenter) for (int i = 0; i < 3; i++) v->ref[i] = p[i];
    /* The tracker creeps even with the glasses on a table (0.26 mm/s measured), which carried the
     * screen aside for good. The reference follows the head slowly: a creep stays below 1 cm, a
     * lean is answered at once and a new way of sitting becomes the middle within a minute. */
    double lk = 1 - exp(-dt / POS_REF_TAU_S);
    for (int i = 0; i < 3; i++) v->ref[i] += (p[i] - v->ref[i]) * lk;
    double n = 0, t[3];
    for (int i = 0; i < 3; i++) { t[i] = p[i] - v->ref[i]; n += (t[i] - v->e[i]) * (t[i] - v->e[i]); }
    n = sqrt(n);
    double a = 1 - exp(-dt / 0.05), lim = 1.5 * dt;     /* the screen never runs faster than 1.5 m/s */
    if (n * a > lim) a = lim / n;
    for (int i = 0; i < 3; i++) v->e[i] += (t[i] - v->e[i]) * a;
}
/* Head moved by e (phost world); Rref columns = screen's right, gaze, up; the screen is dist
 * metres away and one metre on it is iz*f/dist source pixels. x, y: source pixel under the
 * middle of the display. Returns how much smaller the source patch gets (1 = no change). */
static inline double pos_parallax(const double e[3], const double Rref[9], double dist, double iz, double f,
                                  double cx, double cy, double *x, double *y) {
    double r = e[0] * Rref[0] + e[1] * Rref[3] + e[2] * Rref[6];
    double g = e[0] * Rref[1] + e[1] * Rref[4] + e[2] * Rref[7];
    double u = e[0] * Rref[2] + e[1] * Rref[5] + e[2] * Rref[8];
    if (r > 0.6) r = 0.6; if (r < -0.6) r = -0.6;
    if (u > 0.6) u = 0.6; if (u < -0.6) u = -0.6;
    double gm = dist * 0.5 < 0.8 ? dist * 0.5 : 0.8;
    if (g > gm) g = gm; if (g < -gm) g = -gm;
    double k = (dist - g) / dist, m = iz * f / dist;
    *x = cx + (*x - cx) * k + r * m;
    *y = cy + (*y - cy) * k - u * m;
    return k;
}
