/* Low-power IMX681 ambient light + visual anti-drift daemon for XREAL One Pro.
 *
 * Modes:
 *   xreal_als           -> one-shot ALS probe, prints "ALS <target> <lux> <Y> <exp_ms> <gain_x>"
 *   xreal_als --daemon  -> persistent daemon on /tmp/xreal_als.sock; keeps Binder IPC
 *                          connected for fast ~380ms probes with 0% idle CPU and 0 mW
 *                          camera power between probes. Frames are processed purely in RAM
 *                          and never saved to disk.
 *
 * Visual anti-drift (zero extra camera power — reuses the exact same RAM frame):
 *   1. Downsamples 1280x720 Y-plane -> 160x90 (8x8 box filter, 14.4 KB in RAM).
 *   2. Rejects dark / featureless scenes (Y_mean < 10 or spatial gradient < 1.8).
 *   3. Runs coarse-to-fine ZNCC (exposure-invariant!) with sub-pixel parabolic refinement
 *      to measure exact horizontal scene shift dx -> visual yaw delta d_yaw_vis.
 *   4. Compares d_yaw_vis with /dev/shm/xreal_pose IMU yaw delta d_yaw_imu over dt,
 *      updates EMA gyro yaw bias rate (rad/s) & residual Anchor yaw error in
 *      /dev/shm/xreal_vis_drift for dpgdc (works in both ANCHOR and FOLLOW modes).
 *
 * A probe only teaches the filter when everything below holds (otherwise it is dropped
 * and the reason is published in last_reject):
 *   - the pose in /dev/shm/xreal_pose is FRESH (phost alive), not a stale quaternion;
 *   - the head was still around both frames (camera->pose latency is then harmless);
 *   - roll barely changed and the vertical image shift matches the IMU pitch change
 *     (pitch/roll do not drift, so a mismatch means parallax / a moving scene);
 *   - the yaw disagreement is at most VIS_MAX_STEP and its rate at most VIS_MAX_RATE.
 * One accepted probe moves the residual by at most VIS_MAX_RESID, so a bad match can not
 * swing the Anchor screen by degrees. A phost restart (new EKF) resets the estimate. */

#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "xreal_vis_drift.h"

#define ALS_SOCK_PATH "/tmp/xreal_als.sock"
#define POSE_SHM_PATH "/dev/shm/xreal_pose"

/* Match phost/xreal_pose.h layout */
struct xreal_pose_shm {
    volatile uint32_t seq;
    volatile uint32_t valid;
    volatile uint64_t t_ns;
    volatile uint64_t mono_ns;
    volatile float    q[4]; /* x y z w, Pilot head frame (X right, Y up, Z back) */
    volatile float    pos[3];
    volatile uint64_t packets;
};

typedef struct {
    void     *vir_addr;   /* +0x00 */
    uint32_t  data_size;  /* +0x08 */
    uint32_t  width;      /* +0x0c */
    uint32_t  height;     /* +0x10 */
    uint32_t  stride;     /* +0x14 */
    uint64_t  timestamp;  /* +0x18 */
    uint32_t  exp_ns;     /* +0x20 */
    uint32_t  reserved;   /* +0x24 */
    uint32_t  gain;       /* +0x28 */
    uint32_t  frame_id;   /* +0x2c */
} als_rgb_frame_t;

static int (*pCreate)(void) = NULL;
static int (*pRelease)(void) = NULL;
static int (*pSetCb)(void *) = NULL;
static int (*pSetRes)(int) = NULL;
static int (*pSetComp)(int) = NULL;
static int (*pStart)(void) = NULL;
static int (*pStop)(void) = NULL;
static int (*g_rel_frame)(void *) = NULL;
static int (*pGetProp)(const char *, char *, const char *) = NULL;

static volatile int g_stop_daemon = 0;
static volatile int g_done = 0;
static int    g_target = -1;
static double g_lux = 0.0, g_ym = 0.0, g_exp_ms = 0.0, g_gain_x = 0.0;
static int    g_cam_ready = 0;

/* Visual anti-drift state (160x90 grayscale in RAM) */
#define VW 160
#define VH 90
/* IMX681 factory fx=956.2 @ 2016px -> ~607px @ 1280px -> ~75.9px @ 160px */
#define VIS_FX_160 76.0
#define VIS_SEARCH_X 24
#define VIS_SEARCH_Y 12
#define VIS_MIN_LUMA 10.0
#define VIS_MIN_GRAD 1.8
#define VIS_MIN_ZNCC 0.72
#define VIS_MAX_RATE  0.004  /* 0.23 deg/s (14 deg/min): above that it is not gyro bias */
#define VIS_MAX_STEP  0.035  /* 2 deg: max IMU-vs-camera yaw disagreement per probe */
#define VIS_MAX_RESID 0.0087 /* 0.5 deg: max residual correction per accepted probe */
#define VIS_MAX_PITCH_MISMATCH 0.026 /* 1.5 deg */
#define VIS_MAX_DROLL 0.035  /* 2 deg */
#define VIS_STILL_RATE 0.06  /* rad/s (3.4 deg/s): head counts as still below this */
#define POSE_MAX_AGE_NS 100000000ull /* pose older than 100 ms = phost not running */

/* last_reject codes */
#define VIS_R_OK        0
#define VIS_R_NO_POSE   1  /* stale / missing IMU pose */
#define VIS_R_MOVING    2  /* head moving around the frame */
#define VIS_R_DARK      3  /* too dark / featureless */
#define VIS_R_NO_PREV   4  /* first usable frame, nothing to compare with yet */
#define VIS_R_DT        5  /* frames too close / too far apart, or big head turn */
#define VIS_R_ZNCC      6  /* no confident match */
#define VIS_R_ROLL      7  /* roll changed */
#define VIS_R_PITCH     8  /* vertical shift does not match pitch (parallax / moving scene) */
#define VIS_R_STEP      9  /* yaw disagreement too large for gyro drift */
#define VIS_R_RESET    10  /* phost restarted: estimate reset */

struct imu_att {
    double yaw, pitch, roll;
    uint64_t mono_ns;  /* when we sampled it */
    uint64_t packets;  /* phost IMU packet counter (drops on phost restart) */
};

static uint8_t g_cur_img[VW * VH];
static uint8_t g_prev_img[VW * VH];
static int     g_have_prev_img = 0;
static int     g_cur_has_img = 0;
static struct imu_att g_cur_att, g_prev_att;
static int     g_cur_imu_ok = 0;
static int     g_cur_still = 0;
static int     g_frames_seen = 0;
static uint64_t g_last_packets = 0;

static struct xreal_pose_shm      *g_pose_shm = NULL;
static struct xreal_vis_drift_shm *g_drift_shm = NULL;
static double g_yaw_bias_rate = 0.0;
static double g_yaw_err_accum = 0.0;
static uint32_t g_vis_updates = 0;

static void on_sig(int sig) { (void)sig; g_stop_daemon = 1; }

static int clamp_int(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static uint64_t mono_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static double wrap_pi(double a) {
    while (a > M_PI)  a -= 2.0 * M_PI;
    while (a < -M_PI) a += 2.0 * M_PI;
    return a;
}

/* Reads a FRESH attitude from phost. Returns 0 when the shm is missing, torn, not yet
 * converged or stale (phost stopped: the last quaternion stays in shm with valid=1). */
static int read_imu_att(struct imu_att *out) {
    if (!g_pose_shm) {
        int fd = open(POSE_SHM_PATH, O_RDONLY);
        if (fd < 0) return 0;
        void *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
        if (m == MAP_FAILED) return 0;
        g_pose_shm = (struct xreal_pose_shm *)m;
    }
    struct xreal_pose_shm *sh = g_pose_shm;
    double q[4];
    uint64_t pose_mono = 0, packets = 0;
    uint32_t valid = 0, s1, s2;
    int tries = 0;
    do {
        s1 = sh->seq;
        __sync_synchronize();
        for (int i = 0; i < 4; i++) q[i] = sh->q[i];
        pose_mono = sh->mono_ns;
        packets = sh->packets;
        valid = sh->valid;
        __sync_synchronize();
        s2 = sh->seq;
    } while ((s1 != s2 || (s1 & 1)) && ++tries < 8);
    if (tries >= 8 || !valid || packets < 1000) return 0;
    uint64_t now = mono_now_ns();
    if (pose_mono == 0 || now < pose_mono || now - pose_mono > POSE_MAX_AGE_NS) return 0;
    double x = q[0], y = q[1], z = q[2], w = q[3];
    /* Y-up frame, YXZ order (same as dpgdc / keyboard) */
    out->yaw = atan2(2.0 * (w * y + x * z), 1.0 - 2.0 * (x * x + y * y));
    double sp = 2.0 * (w * x - y * z);
    if (sp > 1.0) sp = 1.0;
    if (sp < -1.0) sp = -1.0;
    out->pitch = asin(sp);
    out->roll = atan2(2.0 * (w * z + x * y), 1.0 - 2.0 * (x * x + z * z));
    out->mono_ns = now;
    out->packets = packets;
    return 1;
}

static void init_drift_shm(void) {
    if (g_drift_shm) return;
    int fd = open(XREAL_VIS_DRIFT_SHM, O_RDWR | O_CREAT, 0666);
    if (fd < 0) return;
    if (ftruncate(fd, 4096) != 0) { close(fd); return; }
    void *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return;
    g_drift_shm = (struct xreal_vis_drift_shm *)m;
    memset(g_drift_shm, 0, sizeof(*g_drift_shm));
    g_drift_shm->magic = XREAL_VIS_DRIFT_MAGIC;
}

static uint64_t g_accept_mono_ns = 0;

static void publish_drift_shm(float zncc, float grad, float dx, float dy, uint32_t reason) {
    init_drift_shm();
    if (!g_drift_shm) return;
    uint32_t s = g_drift_shm->seq + 1;
    g_drift_shm->seq = s;
    __sync_synchronize();
    g_drift_shm->magic = XREAL_VIS_DRIFT_MAGIC;
    g_drift_shm->valid = (g_vis_updates > 0) ? 1u : 0u;
    g_drift_shm->updates = g_vis_updates;
    g_drift_shm->mono_ns = mono_now_ns();
    g_drift_shm->yaw_bias_rate = g_yaw_bias_rate;
    g_drift_shm->yaw_err_accum = g_yaw_err_accum;
    g_drift_shm->last_zncc = zncc;
    g_drift_shm->last_grad = grad;
    g_drift_shm->last_dx_px = dx;
    g_drift_shm->last_dy_px = dy;
    g_drift_shm->accept_mono_ns = g_accept_mono_ns;
    g_drift_shm->last_reject = reason;
    __sync_synchronize();
    g_drift_shm->seq = s + 1;
}

/* Compute Zero-Mean Normalized Cross-Correlation on central template window */
static float zncc_at(const uint8_t *a, const uint8_t *b, int dx, int dy) {
    const int x0 = VIS_SEARCH_X + 2;
    const int x1 = VW - VIS_SEARCH_X - 2;
    const int y0 = VIS_SEARCH_Y + 2;
    const int y1 = VH - VIS_SEARCH_Y - 2;
    double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
    int n = 0;
    /* Step by 2 in x & y for ultra-fast evaluation (<1.5ms total) */
    for (int y = y0; y < y1; y += 2) {
        const uint8_t *ra = a + y * VW;
        const uint8_t *rb = b + (y + dy) * VW + dx;
        for (int x = x0; x < x1; x += 2) {
            double va = ra[x];
            double vb = rb[x];
            sa += va; sb += vb;
            saa += va * va; sbb += vb * vb;
            sab += va * vb;
            n++;
        }
    }
    if (n < 64) return -1.0f;
    double inv = 1.0 / (double)n;
    double ma = sa * inv, mb = sb * inv;
    double va = saa - sa * ma;
    double vb = sbb - sb * mb;
    double den = sqrt(va * vb);
    if (den < 1e-3) return -1.0f;
    return (float)((sab - sa * mb) / den);
}

static void drift_reset(void) {
    g_yaw_bias_rate = 0.0;
    g_yaw_err_accum = 0.0;
    g_vis_updates = 0;
    g_accept_mono_ns = 0;
    g_have_prev_img = 0;
}

/* Keep the current frame as the reference for the next probe. Only still frames with a
 * fresh pose are kept; a moving frame leaves the older still reference in place. */
static void keep_as_prev(void) {
    memcpy(g_prev_img, g_cur_img, sizeof(g_prev_img));
    g_prev_att = g_cur_att;
    g_have_prev_img = 1;
}

static void process_visual_drift(void) {
    if (!g_cur_has_img) return;
    if (!g_cur_imu_ok) {
        publish_drift_shm(0.0f, 0.0f, 0.0f, 0.0f, VIS_R_NO_POSE);
        return;
    }
    /* phost restarted -> new EKF, new gyro bias: the learned estimate is meaningless now */
    if (g_last_packets && g_cur_att.packets < g_last_packets) {
        drift_reset();
        g_last_packets = g_cur_att.packets;
        publish_drift_shm(0.0f, 0.0f, 0.0f, 0.0f, VIS_R_RESET);
        if (g_cur_still) keep_as_prev();
        return;
    }
    g_last_packets = g_cur_att.packets;

    if (!g_cur_still) {
        publish_drift_shm(0.0f, 0.0f, 0.0f, 0.0f, VIS_R_MOVING);
        return;
    }

    /* Check spatial gradient (reject pitch-black or blank wall frames) */
    double grad_sum = 0.0;
    int gcnt = 0;
    for (int y = 4; y < VH - 4; y += 2) {
        const uint8_t *r = g_cur_img + y * VW;
        for (int x = 4; x < VW - 4; x += 2) {
            int gx = (int)r[x + 1] - (int)r[x - 1];
            int gy = (int)r[x + VW] - (int)r[x - VW];
            if (gx < 0) gx = -gx;
            if (gy < 0) gy = -gy;
            grad_sum += (double)(gx + gy);
            gcnt++;
        }
    }
    float grad = gcnt > 0 ? (float)(grad_sum / (double)gcnt) : 0.0f;

    if (g_ym < VIS_MIN_LUMA || grad < VIS_MIN_GRAD) {
        /* Dark / low-contrast scene: keep existing learned bias, do not corrupt */
        publish_drift_shm(0.0f, grad, 0.0f, 0.0f, VIS_R_DARK);
        g_have_prev_img = 0;
        return;
    }

    if (!g_have_prev_img || g_cur_att.mono_ns <= g_prev_att.mono_ns) {
        publish_drift_shm(0.0f, grad, 0.0f, 0.0f, VIS_R_NO_PREV);
        keep_as_prev();
        return;
    }

    double dt = (double)(g_cur_att.mono_ns - g_prev_att.mono_ns) * 1e-9;
    double d_yaw_imu = wrap_pi(g_cur_att.yaw - g_prev_att.yaw);
    double d_pitch_imu = g_cur_att.pitch - g_prev_att.pitch;
    double d_roll_imu = wrap_pi(g_cur_att.roll - g_prev_att.roll);

    if (dt < 4.0 || dt > 60.0 || fabs(d_yaw_imu) >= 0.28) {
        publish_drift_shm(0.0f, grad, 0.0f, 0.0f, VIS_R_DT);
        keep_as_prev();
        return;
    }
    if (fabs(d_roll_imu) > VIS_MAX_DROLL) {
        publish_drift_shm(0.0f, grad, 0.0f, 0.0f, VIS_R_ROLL);
        keep_as_prev();
        return;
    }

    /* Coarse search (step 3 px) */
    int best_dx = 0, best_dy = 0;
    float best_c = -2.0f;
    for (int dy = -VIS_SEARCH_Y; dy <= VIS_SEARCH_Y; dy += 3) {
        for (int dx = -VIS_SEARCH_X; dx <= VIS_SEARCH_X; dx += 3) {
            float c = zncc_at(g_prev_img, g_cur_img, dx, dy);
            if (c > best_c) { best_c = c; best_dx = dx; best_dy = dy; }
        }
    }
    /* Fine search (+/- 2 px around coarse peak) */
    int cx = best_dx, cy = best_dy;
    for (int dy = cy - 2; dy <= cy + 2; dy++) {
        if (dy < -VIS_SEARCH_Y || dy > VIS_SEARCH_Y) continue;
        for (int dx = cx - 2; dx <= cx + 2; dx++) {
            if (dx < -VIS_SEARCH_X || dx > VIS_SEARCH_X) continue;
            float c = zncc_at(g_prev_img, g_cur_img, dx, dy);
            if (c > best_c) { best_c = c; best_dx = dx; best_dy = dy; }
        }
    }
    /* Parabolic sub-pixel refinement in X & Y */
    float sub_dx = (float)best_dx;
    float sub_dy = (float)best_dy;
    if (best_dx > -VIS_SEARCH_X && best_dx < VIS_SEARCH_X) {
        float cl = zncc_at(g_prev_img, g_cur_img, best_dx - 1, best_dy);
        float cr = zncc_at(g_prev_img, g_cur_img, best_dx + 1, best_dy);
        float denom = 2.0f * (cl - 2.0f * best_c + cr);
        if (fabsf(denom) > 1e-5f) {
            float off = (cl - cr) / denom;
            if (off > -0.6f && off < 0.6f) sub_dx += off;
        }
    }
    if (best_dy > -VIS_SEARCH_Y && best_dy < VIS_SEARCH_Y) {
        float cu = zncc_at(g_prev_img, g_cur_img, best_dx, best_dy - 1);
        float cd = zncc_at(g_prev_img, g_cur_img, best_dx, best_dy + 1);
        float denom = 2.0f * (cu - 2.0f * best_c + cd);
        if (fabsf(denom) > 1e-5f) {
            float off = (cu - cd) / denom;
            if (off > -0.6f && off < 0.6f) sub_dy += off;
        }
    }

    uint32_t reason = VIS_R_OK;
    /* A peak on the edge of the search window is not a real peak (true shift outside
     * the window, or a repetitive texture): never learn from it. */
    int on_edge = best_dx <= -VIS_SEARCH_X || best_dx >= VIS_SEARCH_X ||
                  best_dy <= -VIS_SEARCH_Y || best_dy >= VIS_SEARCH_Y;
    if (best_c < VIS_MIN_ZNCC || on_edge) {
        reason = VIS_R_ZNCC;
    } else {
        /* Pitch does not drift (gravity-referenced), so the vertical image shift must be
         * explained by the IMU pitch change. Sign-agnostic on purpose: the camera's
         * vertical orientation is not verified, the magnitude check is enough to catch
         * parallax and moving scenes. */
        double d_pitch_vis = atan2((double)sub_dy, VIS_FX_160);
        if (fabs(fabs(d_pitch_vis) - fabs(d_pitch_imu)) > VIS_MAX_PITCH_MISMATCH) {
            reason = VIS_R_PITCH;
        } else {
            /* When head turns left (+yaw in Pilot Y-up frame), scene shifts RIGHT (+dx in image). */
            double d_yaw_vis = atan2((double)sub_dx, VIS_FX_160);
            double yaw_drift = wrap_pi(d_yaw_imu - d_yaw_vis);
            double inst_rate = yaw_drift / dt;
            if (fabs(yaw_drift) > VIS_MAX_STEP || fabs(inst_rate) > VIS_MAX_RATE) {
                reason = VIS_R_STEP;
            } else {
                /* Residual = drift the display did NOT already remove with the old bias */
                double residual = yaw_drift - g_yaw_bias_rate * dt;
                double alpha = (g_vis_updates < 3) ? 0.30 : 0.15;
                g_yaw_bias_rate += (inst_rate - g_yaw_bias_rate) * alpha;
                if (g_yaw_bias_rate > VIS_MAX_RATE) g_yaw_bias_rate = VIS_MAX_RATE;
                if (g_yaw_bias_rate < -VIS_MAX_RATE) g_yaw_bias_rate = -VIS_MAX_RATE;
                double step = residual * 0.5;
                if (step > VIS_MAX_RESID) step = VIS_MAX_RESID;
                if (step < -VIS_MAX_RESID) step = -VIS_MAX_RESID;
                /* No absolute clamp: dpgdc uses the change since its last recenter */
                g_yaw_err_accum = wrap_pi(g_yaw_err_accum + step);
                g_vis_updates++;
                g_accept_mono_ns = mono_now_ns();
            }
        }
    }
    publish_drift_shm(best_c, grad, sub_dx, sub_dy, reason);
    keep_as_prev();
}

static int camera_is_plugged(void) {
    if (!pGetProp) return 1;
    char st[32] = {0};
    if (pGetProp("sys.bsp.cam_plug_status", st, "") == 0) {
        return strcmp(st, "plug_in") == 0;
    }
    return 1;
}

static void on_frame(const als_rgb_frame_t *info, uint32_t arg1, uint64_t phy,
                     int flag, const void *ext, void *handle) {
    (void)arg1; (void)phy; (void)flag; (void)ext;
    if (!g_done && info && info->vir_addr) {
        /* Capture IMU attitude as close as possible to the camera frame */
        g_cur_imu_ok = read_imu_att(&g_cur_att);
        g_frames_seen++;

        const uint8_t *y = (const uint8_t *)info->vir_addr;
        uint32_t w = (info->width >= 320 && info->width <= 4096) ? info->width : 1280;
        uint32_t h = (info->height >= 240 && info->height <= 3072) ? info->height : 720;
        uint32_t stride = (info->stride >= w && info->stride <= 8192) ? info->stride : w;

        /* Single pass: build 160x90 grayscale in RAM AND compute Y_mean */
        uint64_t total_sum = 0;
        uint32_t sx = w / VW;
        uint32_t sy = h / VH;
        if (sx < 1) sx = 1;
        if (sy < 1) sy = 1;
        for (int gy = 0; gy < VH; gy++) {
            uint32_t by = (uint32_t)gy * sy;
            uint8_t *dst = g_cur_img + gy * VW;
            for (int gx = 0; gx < VW; gx++) {
                uint32_t bx = (uint32_t)gx * sx;
                /* 2x2 sub-sample inside each 8x8 cell (even X safe for NV12/YUYV) */
                uint32_t x0 = bx & ~1u;
                uint32_t x1 = (bx + sx / 2) & ~1u;
                uint32_t y0 = by;
                uint32_t y1 = by + sy / 2;
                uint32_t v = (uint32_t)y[y0 * stride + x0] + (uint32_t)y[y0 * stride + x1] +
                             (uint32_t)y[y1 * stride + x0] + (uint32_t)y[y1 * stride + x1];
                uint8_t px = (uint8_t)(v >> 2);
                dst[gx] = px;
                total_sum += px;
            }
        }
        g_cur_has_img = 1;

        double ym = (double)total_sum / (double)(VW * VH);
        /* Only 2 start-up frames are dropped (patched camera service), so auto-exposure may
         * not have settled: a clipped (Y>235) or black (Y<4) frame does not carry a usable
         * exposure ratio. Wait for a later frame, but never more than 6. */
        if ((ym > 235.0 || ym < 4.0) && g_frames_seen < 6) {
            if (g_rel_frame) g_rel_frame(handle);
            return;
        }
        double exp_ms = info->exp_ns > 0 ? (double)info->exp_ns / 1000000.0 : 33.3;
        double gain_x = info->gain > 0 ? (double)info->gain / 256.0 : 1.0;
        if (exp_ms < 0.05) exp_ms = 0.05;
        if (gain_x < 0.25) gain_x = 0.25;
        double lux = (ym < 1.0 ? 1.0 : ym) / (exp_ms * gain_x);

        /* Map log2(lux) from [-1.0 (dark room, ~0.5 lux), +5.3 (daylight, ~40 lux)] -> OLED [160..500] (32%..100%) */
        double ev = log(lux) / 0.6931471805599453;
        double t = (ev - (-1.0)) / (5.3 - (-1.0));
        if (t < 0.0) t = 0.0;
        if (t > 1.0) t = 1.0;
        int target = 160 + (int)(t * 340.0 + 0.5);
        g_target = clamp_int(((target + 5) / 10) * 10, 160, 500);
        g_lux = lux;
        g_ym = ym;
        g_exp_ms = exp_ms;
        g_gain_x = gain_x;
        __sync_synchronize(); /* publish results before the flag (ARM64 is weakly ordered) */
        g_done = 1;
    }
    if (g_rel_frame) g_rel_frame(handle);
}

static int cam_init(void) {
    if (g_cam_ready) return 0;
    if (!camera_is_plugged()) return -2;
    if (!pCreate) {
        void *lib = dlopen("/lib/librgb_camera.so", RTLD_NOW | RTLD_GLOBAL);
        if (!lib) return -1;
        pCreate     = dlsym(lib, "NRRgbCameraCreate");
        pRelease    = dlsym(lib, "NRRgbCameraRelease");
        pSetCb      = dlsym(lib, "NRRgbCameraInitSetCallback");
        pSetRes     = dlsym(lib, "NRRgbCameraInitSetImageResolution");
        pSetComp    = dlsym(lib, "NRRgbCameraInitSetCompression");
        pStart      = dlsym(lib, "NRRgbCameraStart");
        pStop       = dlsym(lib, "NRRgbCameraStop");
        g_rel_frame = dlsym(lib, "NRRgbCameraReleaseFrame");
        if (!pCreate || !pRelease || !pSetCb || !pSetRes || !pSetComp || !pStart || !pStop || !g_rel_frame)
            return -1;
    }
    if (pCreate() != 0) return -1;
    pSetCb((void *)on_frame);
    pSetRes(2);  /* 1280x720 30fps */
    pSetComp(0); /* uncompressed NV12/YUV in RAM */
    g_cam_ready = 1;
    return 0;
}

static void cam_deinit(void) {
    if (g_cam_ready && pRelease) pRelease();
    g_cam_ready = 0;
}

static int do_probe(char *out, size_t out_sz, int do_vis) {
    if (!camera_is_plugged()) {
        cam_deinit();
        return -2;
    }
    if (cam_init() != 0) return -1;

    g_done = 0;
    g_cur_has_img = 0;
    g_cur_imu_ok = 0;
    g_cur_still = 0;
    g_frames_seen = 0;
    g_target = -1;
    if (pStart() != 0) {
        cam_deinit();
        return -1;
    }
    for (int i = 0; i < 60 && !g_done; i++) usleep(20000);
    pStop();
    cam_deinit(); /* always release rgbClientServer so other apps / restarts never hit ret:5 */

    if (!g_done) return -1;
    __sync_synchronize();
    if (do_vis) {
        /* Head still around the frame? Compare the frame-time attitude with a fresh one
         * taken now (after stop/release, typically 50-300 ms later). */
        struct imu_att now_att;
        if (g_cur_imu_ok && read_imu_att(&now_att) && now_att.mono_ns > g_cur_att.mono_ns) {
            double dt = (double)(now_att.mono_ns - g_cur_att.mono_ns) * 1e-9;
            double dang = fabs(wrap_pi(now_att.yaw - g_cur_att.yaw)) +
                          fabs(now_att.pitch - g_cur_att.pitch) +
                          fabs(wrap_pi(now_att.roll - g_cur_att.roll));
            if (dt >= 0.02 && dt <= 1.0 && dang / dt < VIS_STILL_RATE) g_cur_still = 1;
        }
        process_visual_drift();
    }

    return snprintf(out, out_sz, "ALS %d %.3f %.1f %.2f %.2f\n",
                    g_target, g_lux, g_ym, g_exp_ms, g_gain_x);
}

static int run_daemon(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) return 1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, ALS_SOCK_PATH, sizeof(addr.sun_path) - 1);
    unlink(ALS_SOCK_PATH);
    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(sfd, 4) != 0) {
        close(sfd);
        return 1;
    }

    init_drift_shm();

    while (!g_stop_daemon) {
        struct pollfd pf = {.fd = sfd, .events = POLLIN};
        int r = poll(&pf, 1, 500);
        if (r <= 0) continue;
        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) continue;
        char resp[128];
        int len = do_probe(resp, sizeof(resp), 1);
        if (len > 0) {
            ssize_t wr = write(cfd, resp, (size_t)len);
            (void)wr;
        }
        close(cfd);
    }

    cam_deinit();
    close(sfd);
    unlink(ALS_SOCK_PATH);
    return 0;
}

int main(int argc, char **argv) {
    int daemon_mode = (argc > 1 && strcmp(argv[1], "--daemon") == 0);

    int out_fd = dup(1);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
        dup2(devnull, 1);
        dup2(devnull, 2);
        close(devnull);
    }

    void *plib = dlopen("/lib/libproperty_service.so", RTLD_NOW | RTLD_GLOBAL);
    if (plib) pGetProp = dlsym(plib, "GetPropertyWrapper");

    if (daemon_mode) {
        if (out_fd >= 0) close(out_fd);
        return run_daemon();
    }

    char resp[128];
    int len = do_probe(resp, sizeof(resp), 0);
    cam_deinit();
    if (len > 0 && out_fd >= 0) {
        ssize_t wr = write(out_fd, resp, (size_t)len);
        (void)wr;
    }
    if (out_fd >= 0) close(out_fd);
    return len > 0 ? 0 : 1;
}
