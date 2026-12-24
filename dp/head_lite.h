/* head_lite.h - light 3DoF orientation: gyro integration, gravity correction, gyro zero
 * found while the head rests. Replaces the EKF of libnr_perception (about a quarter of a
 * CPU core) for the screen; it uses the same frames, so every reader of the pose shm keeps
 * working: input = NRImuData axes (rad/s, m/s^2), output q = body -> world, world +Y up,
 * output body = input turned 180 deg about X (measured against the EKF).
 * The EKF cannot simply be fed less often: at 500 samples/s its error grew 20 times. */
#ifndef HEAD_LITE_H
#define HEAD_LITE_H
#include <math.h>
#include <stdio.h>
#include <string.h>
#define HL_WIN 500                 /* samples per rest window (0.5 s at 1 kHz) */
#define HL_REST_RANGE 0.020f       /* rad/s peak to peak of the 8-sample mean */
#define HL_BIAS_FIRST 0.035f       /* largest zero offset believed, rad/s (2 deg/s) */
#define HL_BIAS_STEP 0.010f        /* once known, a slow pan is not taken for an offset */
struct head_lite {
    float q[4];                    /* x y z w */
    float b[3], wf[3];             /* gyro zero, smoothed rate for the prediction */
    float s8[3], lo[3], hi[3];
    double sum[3];
    int n8, n, rests, started;
    float age;                     /* seconds since start, for the fast initial levelling */
    unsigned long long t;
};
static inline void hl_mul_small(float q[4], float x, float y, float z)
{   /* q = q * exp(v/2), v in rad; exact enough for |v| < 0.3 */
    x *= 0.5f; y *= 0.5f; z *= 0.5f;
    float n2 = x*x + y*y + z*z, s = 1.f - n2/6.f, c = 1.f - 0.5f*n2 + n2*n2/24.f;
    x *= s; y *= s; z *= s;
    float a = q[0], b = q[1], d = q[2], w = q[3];
    q[0] = w*x + a*c + b*z - d*y;
    q[1] = w*y - a*z + b*c + d*x;
    q[2] = w*z + a*y - b*x + d*c;
    q[3] = w*c - a*x - b*y - d*z;
    float k = 1.5f - 0.5f*(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
    for (int i = 0; i < 4; i++) q[i] *= k;
}
static inline void hl_rest(struct head_lite *h, const float w[3])
{
    for (int i = 0; i < 3; i++) { h->s8[i] += w[i]; h->sum[i] += w[i]; }
    h->n++;
    if (++h->n8 == 8) {
        for (int i = 0; i < 3; i++) {
            float m = h->s8[i] * 0.125f;
            if (h->n == 8 || m < h->lo[i]) h->lo[i] = m;
            if (h->n == 8 || m > h->hi[i]) h->hi[i] = m;
            h->s8[i] = 0;
        }
        h->n8 = 0;
        for (int i = 0; i < 3; i++) if (h->hi[i] - h->lo[i] > HL_REST_RANGE) goto reset;
    }
    if (h->n < HL_WIN) return;
    float lim = h->rests ? HL_BIAS_STEP : HL_BIAS_FIRST, m[3];
    for (int i = 0; i < 3; i++) {
        m[i] = (float)(h->sum[i] / h->n);
        if (fabsf(m[i] - h->b[i]) > lim) goto reset;
    }
    h->rests++;
    float k = h->rests < 20 ? 1.f / h->rests : 0.05f;
    for (int i = 0; i < 3; i++) h->b[i] += k * (m[i] - h->b[i]);
reset:
    h->n = h->n8 = 0;
    memset(h->s8, 0, sizeof h->s8); memset(h->sum, 0, sizeof h->sum);
}
/* One IMU sample; t in ns of the IMU clock. */
static inline void head_lite_feed(struct head_lite *h, const float gyro[3], const float acc[3],
                                  unsigned long long t)
{
    const float w[3] = {gyro[0], -gyro[1], -gyro[2]}, a[3] = {acc[0], -acc[1], -acc[2]};
    float g2 = a[0]*a[0] + a[1]*a[1] + a[2]*a[2];
    if (!h->started) {
        if (!(g2 > 25.f && g2 < 225.f)) return;
        float k = 1.f / sqrtf(g2), x = a[0]*k, y = a[1]*k, z = a[2]*k;
        /* shortest turn that brings the measured "up" to world +Y: axis a x Y = (-z, 0, x) */
        if (y > -0.999f) { h->q[0] = -z; h->q[1] = 0; h->q[2] = x; h->q[3] = 1.f + y; }
        else { h->q[0] = 1; h->q[1] = h->q[2] = h->q[3] = 0; }
        float n = 1.f / sqrtf(h->q[0]*h->q[0] + h->q[2]*h->q[2] + h->q[3]*h->q[3]);
        for (int i = 0; i < 4; i++) h->q[i] *= n;
        h->t = t; h->started = 1; h->age = 0;
        return;
    }
    if (t <= h->t) return;
    float dt = (float)(t - h->t) * 1e-9f;
    h->t = t;
    if (dt > 0.05f) dt = 0.05f;
    hl_rest(h, w);
    if (h->age < 10.f) h->age += dt;
    float r[3], d[3];
    for (int i = 0; i < 3; i++) {
        r[i] = w[i] - h->b[i];
        h->wf[i] += (r[i] - h->wf[i]) * 0.3f;   /* ~3 ms */
        d[i] = r[i] * dt;
    }
    if (g2 > 86.5f && g2 < 106.f) {              /* |a| within 0.5 m/s^2 of g: no push */
        float x = h->q[0], y = h->q[1], z = h->q[2], q3 = h->q[3];
        const float u[3] = {2*(x*y + q3*z), 1 - 2*(x*x + z*z), 2*(y*z - q3*x)};   /* world up in body */
        float k = dt * (h->age < 1.f ? 3.f : 0.15f) * 0.102f;
        d[0] += k * (a[1]*u[2] - a[2]*u[1]);
        d[1] += k * (a[2]*u[0] - a[0]*u[2]);
        d[2] += k * (a[0]*u[1] - a[1]*u[0]);
    }
    hl_mul_small(h->q, d[0], d[1], d[2]);
}
/* Factory zero from the calibration JSON (rad/s, input axes): used until the first rest. */
static inline void head_lite_factory_zero(struct head_lite *h, const char *json)
{
    float g[3];
    const char *p = strstr(json, "\"gyro_bias\"");
    if (!p || !(p = strchr(p, '[')) || sscanf(p, "[ %f , %f , %f", &g[0], &g[1], &g[2]) != 3) return;
    for (int i = 0; i < 3; i++) if (!(fabsf(g[i]) < HL_BIAS_FIRST)) return;
    h->b[0] = g[0]; h->b[1] = -g[1]; h->b[2] = -g[2];
}
/* Orientation `ahead` seconds after the last sample. */
static inline void head_lite_pose(const struct head_lite *h, float ahead, float q[4])
{
    memcpy(q, h->q, sizeof h->q);
    hl_mul_small(q, h->wf[0]*ahead, h->wf[1]*ahead, h->wf[2]*ahead);
}
#endif
