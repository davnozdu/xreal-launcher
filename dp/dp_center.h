/* Unobtrusive centring of the anchored screen (auto_center). Pure maths, see tests/dp_center.c.
 * R, Rref: head and screen, columns = right, gaze, up in phost's world (+Y up).
 *  1. drift: the head's mean heading against the screen; the screen turns about the vertical
 *     towards it, nearly only while the head itself turns - then the eye cannot tell;
 *  2. glide: a rest well off the middle brings the screen over, from standstill to standstill. */
#pragma once
#include <math.h>
#include <string.h>
#define CD (M_PI / 180)
struct center_cfg { double tau, still, gain, vmax, side, in_hold, edge_hold, far_hold, v_hold, glide; };
/* auto_center 1 = SOFT, 2 = FAST */
static const struct center_cfg k_center[2] = {
    {25, 0.05 * CD, 0.06, 1.5 * CD, 15 * CD, 12, 3.0, 1.0, 1.8, 0.7},
    {15, 0.15 * CD, 0.10, 3.0 * CD, 15 * CD, 8, 2.0, 0.7, 1.5, 0.55}};
/* How long the head must stay there before the screen comes over; 0 = never. h, v: offset of the gaze,
 * half_w, half_h: half of the screen as seen by the viewer (rad).
 * Inside the screen it is a look into a corner (a map, a text in a game): leave the screen alone for
 * long. Well past its edge there is nothing left to read: hardly any waiting. */
static inline double center_hold(const struct center_cfg *c, double h, double v, double half_w, double half_h) {
    if (half_w < 17 * CD) half_w = 17 * CD;
    double lim_v = half_h + 13 * CD, past = h - half_w;
    if (v > lim_v) return c->v_hold;                    /* usually the phone or the keyboard */
    if (past > 14 * CD) { double k = (past - 14 * CD) / (20 * CD); return c->far_hold * (k > 1 ? .5 : 1 - .5 * k); }
    if (past > 4 * CD) return c->edge_hold;
    return h > c->side ? c->in_hold : 0;
}
/* The same from the gaze itself (unit vector: x aside, y up/down, z ahead). The height is the true elevation:
 * near 90 deg aside, atan2(y, z) would take a slightly lowered head for a look at the phone. */
static inline double center_hold_gaze(const struct center_cfg *c, double x, double y, double z, double half_w, double half_h) {
    y = fabs(y);
    return center_hold(c, atan2(fabs(x), z), asin(y > 1 ? 1 : y), half_w, half_h);
}
struct center {
    double mean, v, w, prev; int have, on;          /* drift */
    double g_t, g_T, target[9]; int gliding;        /* glide */
};
static inline double center_heading(const double *R) { return atan2(R[1], R[7]); }
static inline void center_yaw(double *R, double a) {     /* turn about the world's vertical */
    double c = cos(a), s = sin(a);
    for (int j = 0; j < 3; j++) { double x = R[j], z = R[6 + j]; R[j] = c * x + s * z; R[6 + j] = -s * x + c * z; }
}
/* turn A towards B by the fraction f of the angle between them; returns that angle */
static inline double center_towards(double *A, const double *B, double f) {
    double D[9], S[9], O[9];
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) { D[i * 3 + j] = 0; for (int k = 0; k < 3; k++) D[i * 3 + j] += A[k * 3 + i] * B[k * 3 + j]; }
    double c = (D[0] + D[4] + D[8] - 1) / 2; if (c > 1) c = 1; if (c < -1) c = -1;
    double ang = acos(c), x = D[7] - D[5], y = D[2] - D[6], z = D[3] - D[1], n = sqrt(x * x + y * y + z * z);
    if (n < 1e-9) return ang;
    x /= n; y /= n; z /= n;
    double t = ang * f, ct = cos(t), st = sin(t), vt = 1 - ct;
    double q[9] = {ct + x * x * vt, x * y * vt - z * st, x * z * vt + y * st, y * x * vt + z * st, ct + y * y * vt, y * z * vt - x * st,
                   z * x * vt - y * st, z * y * vt + x * st, ct + z * z * vt};
    memcpy(S, q, sizeof S);
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) { O[i * 3 + j] = 0; for (int k = 0; k < 3; k++) O[i * 3 + j] += A[i * 3 + k] * S[k * 3 + j]; }
    memcpy(A, O, sizeof O);
    return ang;
}
static inline void center_reset(struct center *s) { memset(s, 0, sizeof *s); }
static inline void center_glide_start(struct center *s, const double *R, const double *Rref, double slow) {
    double T[9]; memcpy(T, Rref, sizeof T);
    double ang = center_towards(T, R, 0);
    s->gliding = 1; s->g_t = 0; s->g_T = (1.0 + ang / (40 * CD)) * slow;
    memcpy(s->target, R, sizeof s->target);
}
/* 0..1 over the glide: speed and acceleration are zero at both ends, and the braking is longer than the
 * start - the screen gets going early and settles without a noticeable stop. */
static inline double center_ease(double t) {
    if (t <= 0) return 0; if (t >= 1) return 1;
    double u = 1 - pow(1 - t, 1.4);
    return u * u * u * (10 - 15 * u + 6 * u * u);
}
/* One frame of a glide. Returns the part of the rest covered now (for the head position), 0 = no glide. */
static inline double center_glide(struct center *s, const double *R, double *Rref, double dt) {
    if (!s->gliding) return 0;
    double a = s->g_t / s->g_T, b = (s->g_t + dt) / s->g_T;
    s->g_t += dt;
    if (a < 0.6) center_towards(s->target, R, 1 - exp(-dt * (1 - a / 0.6) / 0.3));     /* still settling: go along, less and less */
    if (b >= 1) { memcpy(Rref, s->target, sizeof s->target); center_reset(s); return 1; }
    double pa = center_ease(a), pb = center_ease(b), f = (pb - pa) / (1 - pa);
    center_towards(Rref, s->target, f);
    s->have = 0; s->mean = s->v = 0; s->on = 0;
    return f;
}
/* One frame of the drift layer: turns Rref, returns by how much (rad). */
static inline double center_drift(struct center *s, const struct center_cfg *c, const double *R, double *Rref, double dt) {
    if (fabs(R[4]) > 0.85 || fabs(Rref[4]) > 0.85) { s->have = 0; s->v = 0; return 0; }     /* no heading straight up or down */
    double hd = center_heading(R), h = remainder(hd - center_heading(Rref), 2 * M_PI);
    if (!s->have) { s->have = 1; s->prev = hd; s->w = 0; }
    s->w += (remainder(hd - s->prev, 2 * M_PI) / dt - s->w) * (1 - exp(-dt / 0.1));
    s->prev = hd;
    if (fabs(h) < c->side) s->mean += (h - s->mean) * (1 - exp(-dt / (s->on ? 8 : c->tau)));
        /* a look aside does not count; on the move the mean must keep up, or it stops half way */
    double m = fabs(s->mean);
    if (m > 2.5 * CD) s->on = 1; else if (m < 0.5 * CD) s->on = 0;
    double v = s->on ? c->still + c->gain * fabs(s->w) : 0;
    if (v > c->vmax) v = c->vmax;
    if (v > m) v = m;                                                               /* slower near the goal */
    if (s->mean < 0) v = -v;
    s->v += (v - s->v) * (1 - exp(-dt / 0.4));
    double d = s->v * dt;
    center_yaw(Rref, d); s->mean -= d;
    return d;
}
