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

#include <dirent.h>
#include "../dp/gray_lux.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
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
static void slog(const char *fmt, ...);
static volatile int g_done = 0;
static int    g_target = -1;
static double g_lux = 0.0, g_ym = 0.0, g_exp_ms = 0.0, g_gain_x = 0.0;
static int    g_cam_ready = 0;

/* Visual anti-drift state (160x90 grayscale in RAM) */
#define VW 160
#define VH 120 /* 2016x1512 (4:3) scaled by 12.6 */
/* IMX681 factory fx=956.2 @ 2016px (= res 9 width) -> 75.9 px @ 160 px */
#define VIS_FX_160 76.0
#define VIS_SEARCH_X 24
#define VIS_SEARCH_Y 12
#define VIS_MIN_LUMA 6.0   /* mean Y above black level */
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

    if (dt < 4.0 || dt > 240.0 || fabs(d_yaw_imu) >= 0.28) {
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

/* ------------------------------------------------------------------ capture
 *
 * What the camera service really delivers (measured on One Pro, 2026-12-07):
 *   res 2  1280x720 30 fps: CF50-COMPRESSED tiles (flag ext[6]=1) whatever
 *          NRRgbCameraInitSetCompression says -> the pixels are NOT an image. Only the
 *          metadata (exp_ns, gain/256) is valid.
 *   res 9  2016x1512 ~12 fps: uncompressed planar 4:2:0, U/V at Y_end+8448/+779008 (Y stride ext[15]); a real
 *          image, but exp_ns/gain are 0 in this mode.
 * So light is measured in two stages:
 *   A) res 2, pixels ignored: wait until auto-exposure settles, lux = K / (exp*gain).
 *   B) res 9, only when A is pinned at its limit (dark room) or the gyro anti-drift
 *      needs a picture: Y above the black level gives the scale below "dark room",
 *      down to complete darkness, and the frame feeds the anti-drift.
 * LUX_K keeps the old curve (old lux = garbage Y ~90 / (exp*gain)). */
#define LUX_K          90.0
#define AE_PIN_EXP_MS  30.0   /* AE limit seen in a dark room: 33.3 ms ... */
#define AE_PIN_GAIN    2.9    /* ... at 3.0x */
#define Y_BLACK        24.0   /* ISP black level of res 9 (dark frames sit at 24..26) */
#define Y_DARK_REF     32.0   /* Y above black at which the dark scale joins the AE scale
                                * (a dark room lit only by a laptop screen measured 11.5) */
#define DARK_REUSE_NS  (75ull * 1000000000ull) /* stage B at most every 75 s when pinned */
#define DRIFT_MIN_NS   (70ull * 1000000000ull) /* anti-drift picture at most every 70 s */

enum { ST_META = 0, ST_IMAGE = 1, ST_PHOTO = 2, ST_STREAM = 3 };

/* ---- общий кадровый буфер для жестов/трекинга (единственный владелец камеры — этот демон) ----
 * Клиент (htd) просит "STREAM <res>", читает /dev/shm/xreal_camstream и не открывает камеру сам.
 * НЕ /dev/shm/xreal_frame: это имя занято кадрами приложений для dpgdc (xreal_frame.h, "XRF1").
 * Пока поток идёт, замер света камеру не трогает (отдаёт последний ответ), PHOTO поток
 * останавливает и после снимка поднимает снова. */
#define STREAM_SHM_PATH "/dev/shm/xreal_camstream"
#define STREAM_SLOT_MAX (2064 * 1552 * 2)        /* Y+UV на слот: хватает на 2016x1512 */
typedef struct {
    volatile uint32_t seq;      /* чётный/нечётный = номер слота */
    uint32_t w, h, stride, uv_stride, y_bytes, uv_bytes, fmt;
    uint64_t ts_ms;
} stream_hdr_t;
#define STREAM_HDR_SIZE 4096
#define STREAM_SHM_SIZE (STREAM_HDR_SIZE + 2 * STREAM_SLOT_MAX)
static int      g_stream_on = 0;
static uint32_t g_stream_res = 2;
static int      g_stream_fd = -1;
static uint8_t *g_stream_map = NULL;
static uint32_t g_stream_seq = 0;

static void stream_shm_open(void) {
    if (g_stream_map) return;
    g_stream_fd = open(STREAM_SHM_PATH, O_RDWR | O_CREAT, 0600);
    if (g_stream_fd < 0) return;
    if (ftruncate(g_stream_fd, STREAM_SHM_SIZE) != 0) { close(g_stream_fd); g_stream_fd = -1; return; }
    void *m = mmap(NULL, STREAM_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g_stream_fd, 0);
    if (m == MAP_FAILED) { close(g_stream_fd); g_stream_fd = -1; return; }
    g_stream_map = (uint8_t *)m;
    memset(g_stream_map, 0, STREAM_HDR_SIZE);
}
static void stream_publish(const uint8_t *y, int w, int h, int st, const uint8_t *uv, int ust) {
    if (!g_stream_map) return;
    size_t yb = (size_t)st * h, ub = (size_t)ust * (h / 2);
    if (yb + ub > STREAM_SLOT_MAX || yb + ub == 0) return;
    uint32_t slot = (g_stream_seq + 1) & 1u;
    uint8_t *dst = g_stream_map + STREAM_HDR_SIZE + slot * STREAM_SLOT_MAX;
    memcpy(dst, y, yb);
    if (uv) memcpy(dst + yb, uv, ub); else memset(dst + yb, 128, ub);
    stream_hdr_t *hd = (stream_hdr_t *)g_stream_map;
    hd->w = (uint32_t)w; hd->h = (uint32_t)h; hd->stride = (uint32_t)st;
    hd->uv_stride = (uint32_t)ust; hd->y_bytes = (uint32_t)yb; hd->uv_bytes = (uint32_t)ub;
    hd->fmt = uv ? 1 : 0;   /* 1 = Y + UV плоскость, 0 = только Y (UV залит 128) */
    static int logged;
    if (!logged) { logged = 1; fprintf(stderr, "[als] stream frame %dx%d st=%d uv=%d\n", w, h, st, ust); }
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    hd->ts_ms = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    __sync_synchronize();
    g_stream_seq = slot;
    hd->seq = slot + 1;          /* 1 или 2: нечётный/чётный номер слота */
    __sync_synchronize();
}
static volatile int g_stage = ST_META;
static const char *g_photo_path = NULL;
static int g_photo_w = 0, g_photo_h = 0, g_photo_rc = -1;
static int    g_st_frames = 0;
static uint32_t g_last_exp_ns = 0, g_last_gain = 0;
static int    g_stable = 0;
static double g_img_mean = 0.0, g_img_p2 = 0.0;
static double g_dark_factor = 1.0;     /* last stage-B dark factor (0.03..1) */
static uint64_t g_dark_at_ns = 0;      /* when it was measured */

static void meta_frame(const als_rgb_frame_t *info) {
    /* AE needs ~8 frames from a cold start and holds its start values (33.3 ms, 2.0x) for
     * the first ones: "stable" from frame 4 read those as a dark room in daylight
     * (2026-12-08: lux 1.35, lenses left clear in a bright room). Settled = frame >= 10 and
     * the same exp & gain 4 frames running. */
    if (info->exp_ns == g_last_exp_ns && info->gain == g_last_gain) g_stable++;
    else g_stable = 0;
    g_last_exp_ns = info->exp_ns;
    g_last_gain = info->gain;
    g_st_frames++;
    if ((g_st_frames >= 10 && g_stable >= 3) || g_st_frames >= 30) {
        double exp_ms = info->exp_ns > 0 ? (double)info->exp_ns / 1e6 : 33.3;
        double gain_x = info->gain > 0 ? (double)info->gain / 256.0 : 1.0;
        if (exp_ms < 0.02) exp_ms = 0.02;
        if (gain_x < 0.25) gain_x = 0.25;
        g_exp_ms = exp_ms;
        g_gain_x = gain_x;
        __sync_synchronize();
        g_done = 1;
    }
}

static void image_frame(const als_rgb_frame_t *info, const uint32_t *ext) {
    /* res 9 AE needs a few frames too; take the 6th */
    if (++g_st_frames < 6) return;
    if (ext && ext[6] != 0) return; /* compressed: not an image */
    g_cur_imu_ok = read_imu_att(&g_cur_att);
    const uint8_t *y = (const uint8_t *)info->vir_addr;
    uint32_t w = info->width, h = info->height;
    uint32_t st = (ext && ext[15] >= w && ext[15] <= 8192) ? ext[15] : w;
    if (w < VW || h < VH) return;
    /* Uniform scale (keeps the 4:3 aspect and fx): 2016x1512 -> 160x120, 2x2 taps/cell */
    double sx = (double)w / VW, sy = (double)h / VH;
    uint32_t hist[256];
    memset(hist, 0, sizeof(hist));
    uint64_t sum = 0;
    for (int gy = 0; gy < VH; gy++) {
        uint32_t y0 = (uint32_t)(gy * sy), y1 = (uint32_t)(gy * sy + sy * 0.5);
        if (y1 >= h) y1 = h - 1;
        uint8_t *dst = g_cur_img + gy * VW;
        for (int gx = 0; gx < VW; gx++) {
            uint32_t x0 = (uint32_t)(gx * sx), x1 = (uint32_t)(gx * sx + sx * 0.5);
            if (x1 >= w) x1 = w - 1;
            uint32_t v = (uint32_t)y[y0 * st + x0] + y[y0 * st + x1] + y[y1 * st + x0] + y[y1 * st + x1];
            uint8_t px = (uint8_t)(v >> 2);
            dst[gx] = px;
            hist[px]++;
            sum += px;
        }
    }
    uint32_t n = VW * VH, acc = 0;
    int p2 = 0;
    for (int i = 0; i < 256; i++) { acc += hist[i]; if (acc >= n / 50) { p2 = i; break; } }
    g_img_mean = (double)sum / n;
    g_img_p2 = p2;
    g_cur_has_img = 1;
    __sync_synchronize();
    g_done = 1;
}

static inline uint8_t photo_clamp8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : (uint8_t)v); }

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

/* Fast path: firmware libjpeg-turbo 3.0.3 (NEON) straight from the I420 planes, no RGB pass.
 * There is no hardware JPEG encoder on this firmware (no venc block in the kernel). The camera
 * output is full-range BT.601 = JFIF, so the planes go in as they are. */
static int tj_save_i420(const char *path, const uint8_t *y, const uint8_t *u, const uint8_t *v,
                        int w, int h, int sy, int sc, int quality) {
    static int tried;
    static void *(*tinit)(int);
    static int (*tset)(void *, int, int);
    static int (*tplanes)(void *, const unsigned char *const *, int, const int *, int, unsigned char **, size_t *);
    static void (*tfree)(void *);
    static void (*tdestroy)(void *);
    if (!tried) {
        tried = 1;
        void *lib = dlopen("libturbojpeg.so.0", RTLD_NOW);
        if (!lib) lib = dlopen("/lib/libturbojpeg.so", RTLD_NOW);
        if (lib) {
            tinit    = (void *(*)(int))dlsym(lib, "tj3Init");
            tset     = (int (*)(void *, int, int))dlsym(lib, "tj3Set");
            tfree    = (void (*)(void *))dlsym(lib, "tj3Free");
            tdestroy = (void (*)(void *))dlsym(lib, "tj3Destroy");
            tplanes  = (int (*)(void *, const unsigned char *const *, int, const int *, int, unsigned char **, size_t *))
                       dlsym(lib, "tj3CompressFromYUVPlanes8");
            if (!tinit || !tset || !tfree || !tdestroy) tplanes = NULL;
        }
    }
    if (!tplanes) return -1;
    void *hd = tinit(0 /* TJINIT_COMPRESS */);
    if (!hd) return -1;
    int rc = -1;
    if (tset(hd, 3 /* TJPARAM_QUALITY */, quality) == 0 && tset(hd, 4 /* TJPARAM_SUBSAMP */, 2 /* TJSAMP_420 */) == 0) {
        const unsigned char *pl[3] = { y, u, v };
        int st[3] = { sy, sc, sc };
        unsigned char *jpg = NULL;
        size_t jsz = 0;
        if (tplanes(hd, pl, w, st, h, &jpg, &jsz) == 0 && jpg && jsz > 0) {
            FILE *f = fopen(path, "wb");
            if (f) {
                rc = (fwrite(jpg, 1, jsz, f) == jsz) ? 0 : -1;
                if (fclose(f) != 0) rc = -1;
            }
        }
        if (jpg) tfree(jpg);
    }
    tdestroy(hd);
    return rc;
}

static int save_yuv_jpeg(const char *path, const uint8_t *y, const uint8_t *u, const uint8_t *v,
                         int w, int h, int sy, int sc, int subsamp, int quality) {
    (void)subsamp;
    if (tj_save_i420(path, y, u, v, w, h, sy, sc, quality) == 0) return 0;
    uint8_t *rgb = (uint8_t *)malloc((size_t)w * (size_t)h * 3);
    if (!rgb) return -1;
    for (int j = 0; j < h; j++) {
        const uint8_t *ry = y + (size_t)j * (size_t)sy;
        const uint8_t *ru = u + (size_t)(j >> 1) * (size_t)sc;
        const uint8_t *rv = v + (size_t)(j >> 1) * (size_t)sc;
        uint8_t *dst = rgb + (size_t)j * (size_t)w * 3;
        for (int i = 0; i < w; i++) {
            int cx = i >> 1;
            int c = (int)ry[i];
            int d = (int)ru[cx] - 128;
            int e = (int)rv[cx] - 128;
            dst[i * 3 + 0] = photo_clamp8((256 * c + 359 * e + 128) >> 8);
            dst[i * 3 + 1] = photo_clamp8((256 * c - 88 * d - 183 * e + 128) >> 8);
            dst[i * 3 + 2] = photo_clamp8((256 * c + 454 * d + 128) >> 8);
        }
    }
    int rc = stbi_write_jpg(path, w, h, 3, rgb, quality) ? 0 : -1;
    free(rgb);
    return rc;
}

static double g_photo_prev_y = -100.0;
static int g_photo_y_stable = 0;

static void photo_frame(const als_rgb_frame_t *info, const uint32_t *ext) {
    if (ext && ext[6] != 0) return;
    const uint8_t *y = (const uint8_t *)info->vir_addr;
    uint32_t w = info->width, h = info->height;
    uint32_t st = (ext && ext[15] >= w && ext[15] <= 8192) ? ext[15] : w;
    if (!g_photo_path || w < 64 || h < 64) return;

    /* Measure sparse mean luma to wait until ISP AE truly settles */
    uint64_t ysum = 0;
    uint32_t ycnt = 0;
    for (uint32_t j = h / 8; j < h * 7 / 8; j += 16) {
        const uint8_t *row = y + (size_t)j * st;
        for (uint32_t i = w / 8; i < w * 7 / 8; i += 16) {
            ysum += row[i];
            ycnt++;
        }
    }
    double mean_y = ycnt ? (double)ysum / (double)ycnt : 128.0;
    g_st_frames++;
    if (fabs(mean_y - g_photo_prev_y) < 3.0) g_photo_y_stable++;
    else g_photo_y_stable = 0;
    g_photo_prev_y = mean_y;

    /* Require >= 6 frames and either 3 consecutive stable frames (and not clipped white) or >= 26 frames */
    int settled = (g_st_frames >= 6 && g_photo_y_stable >= 2 && mean_y < 230.0);
    if (!settled && g_st_frames < 26) return;
    /* Artosyn ISP res 9 (2016x1512): planar 4:2:0 (CHN_ATTR_..._PLANAR_420), full-range Y.
     * The planes are NOT contiguous: measured on raw dumps (3 frames, edge correlation with Y),
     * U starts at Y_end + 8448 and V at Y_end + 779008, chroma stride 1008 (ext[16]/ext[17]).
     * The second half of the 6 MB buffer is unused. Other sizes: plain I420 guess. */
    uint32_t cs = (ext && ext[16] >= w / 2 && ext[16] <= 4096) ? ext[16] : (st >> 1);
    size_t y_end = (size_t)st * h;
    size_t u_off = y_end, v_off = y_end + (size_t)cs * (h / 2);
    if (w == 2016 && h == 1512 && st == 2016 && cs == 1008) { u_off = y_end + 8448; v_off = y_end + 779008; }
    /* 2880x2088 native-pixel crop (snstype 0x83, see photo_hires_set): measured the same way */
    if (w == 2880 && h == 2088 && st == 2880 && cs == 1440) { u_off = y_end + 8192; v_off = y_end + 1520128; }
    int has_uv = (info->data_size >= v_off + (size_t)cs * (h / 2));
    const uint8_t *u = has_uv ? (y + u_off) : NULL;
    const uint8_t *v = has_uv ? (y + v_off) : NULL;

    size_t plen = strlen(g_photo_path);
    /* Debug: "<path>.raw" dumps the whole buffer, "<path>.raw.txt" the frame header + ext[] */
    if (plen >= 4 && strcmp(g_photo_path + plen - 4, ".raw") == 0) {
        FILE *rf = fopen(g_photo_path, "wb");
        if (rf) { fwrite(y, 1, info->data_size, rf); fclose(rf); }
        char tp[300];
        snprintf(tp, sizeof(tp), "%s.txt", g_photo_path);
        FILE *tf = fopen(tp, "w");
        if (tf) {
            fprintf(tf, "w %u h %u stride %u size %u exp %u gain %u\n", w, h, info->stride,
                    info->data_size, info->exp_ns, info->gain);
            for (int k = 0; ext && k < 32; k++) fprintf(tf, "ext[%d] %u\n", k, ext[k]);
            fclose(tf);
        }
        g_photo_w = (int)w; g_photo_h = (int)h; g_photo_rc = rf ? 0 : -1;
        __sync_synchronize();
        g_done = 1;
        return;
    }
    if (has_uv && plen >= 4 && strcmp(g_photo_path + plen - 4, ".jpg") == 0) {
        if (save_yuv_jpeg(g_photo_path, y, u, v, (int)w, (int)h, (int)st, (int)cs, 2 /* TJSAMP_420 */, 90) == 0) {
            g_photo_w = (int)w; g_photo_h = (int)h; g_photo_rc = 0;
            __sync_synchronize();
            g_done = 1;
            return;
        }
    }

    int step = (w >= 1600) ? 2 : 1;
    int ow = (int)(w / step), oh = (int)(h / step);
    FILE *f = fopen(g_photo_path, "wb");
    if (!f) { g_photo_rc = -1; g_done = 1; return; }
    fprintf(f, "P6\n%d %d\n255\n", ow, oh);
    uint8_t *row = (uint8_t *)malloc((size_t)ow * 3);
    if (row) {
        for (int j = 0; j < oh; j++) {
            uint32_t sy = (uint32_t)(j * step);
            uint32_t cy = sy >> 1;
            for (int i = 0; i < ow; i++) {
                uint32_t sx = (uint32_t)(i * step);
                uint32_t cx = sx >> 1;
                int c = (int)y[(size_t)sy * st + sx];
                int d = has_uv ? ((int)u[(size_t)cy * cs + cx] - 128) : 0;
                int e = has_uv ? ((int)v[(size_t)cy * cs + cx] - 128) : 0;
                row[i * 3 + 0] = photo_clamp8((256 * c + 359 * e + 128) >> 8);
                row[i * 3 + 1] = photo_clamp8((256 * c - 88 * d - 183 * e + 128) >> 8);
                row[i * 3 + 2] = photo_clamp8((256 * c + 454 * d + 128) >> 8);
            }
            fwrite(row, 1, (size_t)ow * 3, f);
        }
        free(row);
        g_photo_w = ow; g_photo_h = oh; g_photo_rc = 0;
    }
    fclose(f);
    __sync_synchronize();
    g_done = 1;
}

/* ---- 6 MP photo: native-pixel 2880x2088 crop instead of the 2x2-binned 2016x1512 ----
 * media_service (libcamera_service) keeps an unordered_map STREAM_TYPE -> StreamAttr built at start
 * from .rodata; res 9 = STREAM_TYPE 39 "pilot 2016x1512 photo" = {snstype 0x81, 1, 2, 2048, 1512, ...}.
 * libstream_xreal already supports snstype 0x83 = 2880x2088 without binning (sensor ImgMode 10,
 * crop_base_on_full_size) and the ISP pools fit it. find_stream_attr() is read at every stream start,
 * so we flip the heap node of type 39 to {0x83, 2880, 2088} for one PHOTO and flip it back right after.
 * Nothing on disk changes; a media_service restart simply rebuilds the original table.
 * (12 MP is not possible: VB pool 2 blocks are 10.66 MB and resizing pools breaks media_service.) */
static const uint32_t ATTR_BIN[6]   = {39, 0x81, 1, 2, 2048, 1512};
static const uint32_t ATTR_HIRES[6] = {39, 0x83, 1, 2, 2880, 2088};
static pid_t g_ms_pid = 0;
static unsigned long g_ms_node = 0;

static int pid_is_media_service(int pid) {
    char p[64], comm[32];
    snprintf(p, sizeof(p), "/proc/%d/comm", pid);
    int fd = open(p, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, comm, sizeof(comm) - 1);
    close(fd);
    if (n <= 0) return 0;
    comm[n] = 0;
    return strcmp(comm, "media_service\n") == 0;
}

static pid_t find_media_service(void) {
    if (g_ms_pid && pid_is_media_service((int)g_ms_pid)) return g_ms_pid;
    for (int pid = 2; pid < 32768; pid++)
        if (pid_is_media_service(pid)) return (pid_t)pid;
    return 0;
}

static int ms_node_matches(int memfd, unsigned long addr, const uint32_t *want) {
    uint32_t cur[6];
    if (pread(memfd, cur, sizeof(cur), (off_t)addr) != (ssize_t)sizeof(cur)) return 0;
    return memcmp(cur, want, sizeof(cur)) == 0;
}

/* Scan the [heap] mapping of media_service for the type-39 node (either state). */
static unsigned long ms_find_node(pid_t pid, int memfd) {
    char p[64], line[256];
    snprintf(p, sizeof(p), "/proc/%d/maps", (int)pid);
    FILE *m = fopen(p, "r");
    if (!m) return 0;
    unsigned long found = 0;
    while (!found && fgets(line, sizeof(line), m)) {
        unsigned long lo, hi;
        if (!strstr(line, "[heap]") || sscanf(line, "%lx-%lx", &lo, &hi) != 2) continue;
        if (hi <= lo || hi - lo > (64ul << 20)) continue;
        uint8_t *buf = (uint8_t *)malloc(hi - lo);
        if (!buf) break;
        ssize_t r = pread(memfd, buf, hi - lo, (off_t)lo);
        for (ssize_t i = 0; r > 24 && i + 24 <= r; i += 8) {
            if (!memcmp(buf + i, ATTR_BIN, 24) || !memcmp(buf + i, ATTR_HIRES, 24)) { found = lo + (unsigned long)i; break; }
        }
        free(buf);
    }
    fclose(m);
    return found;
}

/* hires=1 -> 2880x2088 crop, 0 -> stock binned 2016x1512. Returns 0 when the node is in the wanted state. */
static int photo_hires_set(int hires) {
    const uint32_t *want = hires ? ATTR_HIRES : ATTR_BIN;
    const uint32_t *other = hires ? ATTR_BIN : ATTR_HIRES;
    pid_t pid = find_media_service();
    if (!pid) return -1;
    if (pid != g_ms_pid) { g_ms_pid = pid; g_ms_node = 0; }
    char p[64];
    snprintf(p, sizeof(p), "/proc/%d/mem", (int)pid);
    int fd = open(p, O_RDWR);
    if (fd < 0) return -1;
    int rc = -1;
    /* the cached address is only trusted after its content is verified */
    if (g_ms_node && !ms_node_matches(fd, g_ms_node, want) && !ms_node_matches(fd, g_ms_node, other)) g_ms_node = 0;
    if (!g_ms_node) g_ms_node = ms_find_node(pid, fd);
    if (g_ms_node) {
        if (ms_node_matches(fd, g_ms_node, want)) rc = 0;
        else if (ms_node_matches(fd, g_ms_node, other) &&
                 pwrite(fd, want, 24, (off_t)g_ms_node) == 24 && ms_node_matches(fd, g_ms_node, want)) rc = 0;
    }
    close(fd);
    return rc;
}

static void stream_frame(const als_rgb_frame_t *info, const uint32_t *ext) {
    int w = (int)info->width, h = (int)info->height;
    /* как photo_frame/image_frame: ext[6]=1 — сжатые CF50-тайлы (не картинка), stride в ext[15] */
    if (ext && ext[6] != 0) return;
    int st = (ext && ext[15] >= (uint32_t)w && ext[15] <= 8192) ? (int)ext[15] : w;
    const uint8_t *y = (const uint8_t *)info->vir_addr;
    if (info->data_size && info->data_size < (size_t)st * h) return;
    int ust = st / 2;
    /* Только Y: у res 9 цветность planar 4:2:0 со смещениями (см. photo_frame), за Y_end лежит
     * не UV-плоскость. Трекингу рук нужен серый кадр. */
    stream_publish(y, w, h, st, NULL, ust);
}

static void on_frame(const als_rgb_frame_t *info, uint32_t arg1, uint64_t phy,
                     int flag, const void *ext, void *handle) {
    (void)arg1; (void)phy; (void)flag;
    if (!g_done && info && info->vir_addr) {
        if (g_stage == ST_META) meta_frame(info);
        else if (g_stage == ST_PHOTO) photo_frame(info, (const uint32_t *)ext);
        else if (g_stage == ST_STREAM) stream_frame(info, (const uint32_t *)ext);
        else image_frame(info, (const uint32_t *)ext);
    }
    if (g_rel_frame) g_rel_frame(handle);
}

static int cam_init(int res) {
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
    pSetRes(res);
    pSetComp(0);
    g_cam_ready = 1;
    return 0;
}

static void cam_deinit(void) {
    if (g_cam_ready && pRelease) pRelease();
    g_cam_ready = 0;
}

/* One camera session: 0 ok, -1 failed/timeout, -2 no camera */
static int run_stage(int stage, int res, int timeout_ms) {
    if (!camera_is_plugged()) {
        slog("[als] run_stage plugged=0 (stage=%d)", stage);
        if (stage != ST_STREAM) { cam_deinit(); return -2; }
    }
    g_stage = stage;
    g_done = 0;
    g_st_frames = 0;
    g_stable = 0;
    g_photo_prev_y = -100.0;
    g_photo_y_stable = 0;
    g_last_exp_ns = g_last_gain = 0;
    if (stage == ST_IMAGE) { g_cur_has_img = 0; g_cur_imu_ok = 0; g_cur_still = 0; }
    __sync_synchronize();
    int rc = cam_init(res);
    if (rc != 0) { slog("[als] cam_init(%d)=%d", res, rc); return rc; }
    if (pStart() != 0) { slog("[als] pStart failed"); cam_deinit(); return -1; }
    if (stage == ST_STREAM) {
        slog("[als] stream running (plugged=%d)", camera_is_plugged());
        while (g_stream_on && !g_stop_daemon) usleep(20000);
        slog("[als] stream stopped");
    } else {
        for (int i = 0; i < timeout_ms / 20 && !g_done; i++) usleep(20000);
    }
    pStop();
    cam_deinit(); /* always release rgbClientServer so other apps / restarts never hit ret:5 */
    __sync_synchronize();
    return g_done ? 0 : -1;
}

static char g_last_probe[128];
static int  g_last_probe_len = 0;
static pthread_t g_stream_th;
static int g_stream_running = 0;

static void *stream_thread(void *arg) {
    (void)arg;
    run_stage(ST_STREAM, (int)g_stream_res, 0);
    g_stream_running = 0;
    return NULL;
}
static void stream_stop(void) {
    if (g_stream_running) { g_stream_on = 0; pthread_join(g_stream_th, NULL); g_stream_running = 0; }
}
static void slog(const char *fmt, ...) {
    FILE *f = fopen("/usrdata/opt/var/als_stream.log", "a");
    if (!f) return;
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f); fclose(f);
}
static void stream_start(uint32_t res) {
    stream_stop();
    stream_shm_open();
    if (!g_stream_map) return;
    g_stream_res = res;
    g_stream_on = 1;
    slog("[als] stream_start res=%u", res);
    if (pthread_create(&g_stream_th, NULL, stream_thread, NULL) == 0) g_stream_running = 1;
    else g_stream_on = 0;
}

static int target_for_lux(double lux) {
    /* AE scale (as calibrated by the user): log2 lux -1.0 .. 5.3 -> 160..500 (32..100%).
     * Below it, only reachable through stage B: log2 lux -3 .. -1 -> 100..160 (20..32%). */
    double ev = log(lux > 1e-6 ? lux : 1e-6) / 0.6931471805599453;
    double target;
    if (ev >= -1.0) {
        double t = (ev + 1.0) / 6.3;
        if (t > 1.0) t = 1.0;
        target = 160.0 + t * 340.0;
    } else {
        double t = (ev + 3.0) / 2.0;
        if (t < 0.0) t = 0.0;
        target = 100.0 + t * 60.0;
    }
    return clamp_int((((int)(target + 0.5) + 5) / 10) * 10, 100, 500);
}

static uint64_t g_drift_at_ns = 0;

/* A camera probe can compete with the video decoder. Keep the last
 * brightness and EC level during playback. Check at probe cadence only,
 * including the launcher's one-shot fallback before the daemon starts. */
static int player_running(void) {
    DIR *proc = opendir("/proc");
    if (!proc) return 0;
    int found = 0;
    struct dirent *ent;
    while ((ent = readdir(proc))) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        char path[64], name[32];
        snprintf(path, sizeof(path), "/proc/%.12s/comm", ent->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        found = fgets(name, sizeof(name), f) && !strcmp(name, "xreal_miniplay\n");
        fclose(f);
        if (found) break;
    }
    closedir(proc);
    return found;
}

static int do_probe(char *out, size_t out_sz, int daemon) {
    if (player_running()) return snprintf(out, out_sz, "ERR playback\n");
    g_target = -1;
    g_ym = -1.0;
    int rc = run_stage(ST_META, 2, 1800);
    if (rc != 0) return rc;
    double e = g_exp_ms * g_gain_x;
    double lux = LUX_K / e;
    int pinned = g_exp_ms >= AE_PIN_EXP_MS && g_gain_x >= AE_PIN_GAIN;

    uint64_t now = mono_now_ns();
    struct imu_att probe_att;
    /* only while phost runs (3DoF on): otherwise the picture would cost power for nothing */
    int want_drift = daemon && (g_drift_at_ns == 0 || now - g_drift_at_ns >= DRIFT_MIN_NS) &&
                     read_imu_att(&probe_att);
    int want_dark = pinned && (g_dark_at_ns == 0 || now - g_dark_at_ns >= DARK_REUSE_NS);
    if (want_dark || want_drift) {
        if (run_stage(ST_IMAGE, 9, 1800) == 0 && g_cur_has_img) {
            double black = g_img_p2 < Y_BLACK ? g_img_p2 : Y_BLACK;
            double yex = g_img_mean - black;
            if (yex < 0.0) yex = 0.0;
            g_ym = yex;
            if (pinned) {
                /* Above the dark reference too: this camera pins AE (33 ms x 3) already in an
                 * ordinary daylight room, which then looks like night on the AE scale. The
                 * res 9 picture tells them apart (2026-12-08: night Y 11.6 above black,
                 * daylight room 72), so the factor may lift lux up to 4x. */
                double f = yex / Y_DARK_REF;
                if (f < 0.03) f = 0.03;
                if (f > 4.0) f = 4.0;
                g_dark_factor = f;
                g_dark_at_ns = mono_now_ns();
            }
            if (want_drift) {
                g_drift_at_ns = mono_now_ns();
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
        }
    }
    if (pinned) lux *= g_dark_factor; /* reused for up to 75 s while it stays dark */
    else g_dark_at_ns = 0;            /* left the dark: re-measure next time it is pinned */

    g_lux = lux;
    g_target = target_for_lux(lux);
    return snprintf(out, out_sz, "ALS %d %.3f %.1f %.2f %.2f\n",
                    g_target, g_lux, g_ym, g_exp_ms, g_gain_x);
}

/* sixd (head position) keeps the camera for hours, so the last probe is no answer there:
 * it publishes the light level of its own frames. 0 = no fresh value. */
static int gray_probe(char *out, size_t out_sz) {
    static struct gray_lux *g;
    if (!g) {
        int fd = open("/dev/shm/xreal_graylux", O_RDONLY);
        if (fd < 0) return 0;
        void *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
        if (m == MAP_FAILED) return 0;
        g = m;
    }
    uint64_t at = g->mono_ns, now = mono_now_ns();
    double lux = g->lux;
    if (g->magic != GRAY_LUX_MAGIC || (now > at && now - at > 3000000000ull) || !(lux > 0.0)) return 0;
    g_lux = lux;
    g_target = target_for_lux(lux);
    return snprintf(out, out_sz, "ALS %d %.3f %.1f %.2f %.2f\n", g_target, g_lux, (double)g->mean, (double)g->exp_ms, (double)g->gain);
}

static int htd_active(void) {
    FILE *f = fopen("/usrdata/opt/var/htd.pid", "r");
    if (!f) return 0;
    int pid = 0;
    int ok = (fscanf(f, "%d", &pid) == 1 && pid > 1);
    fclose(f);
    if (!ok) return 0;
    char p[64];
    snprintf(p, sizeof(p), "/proc/%d/comm", pid);
    FILE *cf = fopen(p, "r");
    if (!cf) return 0;
    char comm[32] = "";
    int match = (fgets(comm, sizeof(comm), cf) != NULL && strncmp(comm, "htd_host", 8) == 0);
    fclose(cf);
    return match;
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
    /* a previous instance may have died with the photo stream flipped to 2880x2088 */
    (void)photo_hires_set(0);

    while (!g_stop_daemon) {
        struct pollfd pf = {.fd = sfd, .events = POLLIN};
        int r = poll(&pf, 1, 500);
        if (r <= 0) continue;
        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) continue;
        /* Backwards-compatible command peek (25 ms):
         *   - no input -> legacy ALS probe
         *   - "PHOTO <path>\n" -> serialized color capture via the same camera owner */
        char req[256];
        int is_photo = 0;
        int resume_stream = 0;
        struct pollfd cpf = {.fd = cfd, .events = POLLIN};
        int photo_res = 9;
        if (poll(&cpf, 1, 25) > 0 && (cpf.revents & POLLIN)) {
            ssize_t rn = read(cfd, req, sizeof(req) - 1);
            /* Debug: "PHOTOR <res> <path>" captures with another resolution mode */
            if (rn > 8 && strncmp(req, "PHOTOR ", 7) == 0) {
                req[rn] = 0;
                char *sp = NULL;
                photo_res = (int)strtol(req + 7, &sp, 10);
                if (sp && *sp == ' ') {
                    memmove(req, "PHOTO", 5);
                    memmove(req + 5, sp, strlen(sp) + 1);
                    rn = (ssize_t)strlen(req);
                }
            }
            if (rn >= 7 && strncmp(req, "STREAM ", 7) == 0) {
                req[rn] = 0;
                int res = atoi(req + 7);
                stream_start((uint32_t)(res >= 0 ? res : 2));
                char r2[64];
                int l2 = snprintf(r2, sizeof(r2), "OK STREAM %d\n", res);
                if (l2 > 0) (void)!write(cfd, r2, (size_t)l2);
                close(cfd);
                continue;
            }
            if (rn >= 9 && strncmp(req, "STREAMSTOP", 10) == 0) {
                stream_stop();
                (void)!write(cfd, "OK STOP\n", 8);
                close(cfd);
                continue;
            }
            if (rn > 6 && strncmp(req, "PHOTO ", 6) == 0) {
                resume_stream = g_stream_running;
                stream_stop();   /* один владелец камеры: фото важнее потока */
                req[rn] = 0;
                char *nl = strpbrk(req + 6, "\r\n");
                if (nl) *nl = 0;
                g_photo_path = req + 6;
                g_photo_rc = -1; g_photo_w = 0; g_photo_h = 0;
                is_photo = 1;
            }
        }
        char resp[128];
        int len = 0;
        if (is_photo) {
            /* Brief res-2 AE warmup (~0.35s) settles ISP exposure before capturing full-res res-9 */
            (void)run_stage(ST_META, 2, 1000);
            /* res 9 photos use the 2880x2088 native crop when media_service can be patched;
             * otherwise (or for PHOTOR debug modes) the stock stream is used. Always restored. */
            /* OFF by default: on 2026-12-08 the 5th 2880x2088 capture crashed media_service
             * (stream_control0 NULL write, display dead). Opt-in for experiments only. */
            int hires = (photo_res == 9 && access("/usrdata/opt/var/als_photo_hires", F_OK) == 0 &&
                         photo_hires_set(1) == 0);
            int rc = run_stage(ST_PHOTO, photo_res, hires ? 8000 : (photo_res == 9 ? 3200 : 6000));
            if (hires && photo_hires_set(0) != 0) photo_hires_set(0); /* one retry, never leave it flipped */
            if (rc == 0 && g_photo_rc == 0)
                len = snprintf(resp, sizeof(resp), "OK %d %d\n", g_photo_w, g_photo_h);
            else
                len = snprintf(resp, sizeof(resp), "ERR %d\n", rc);
            g_photo_path = NULL;
            if (resume_stream) stream_start(g_stream_res);
        } else if (g_stream_running || htd_active()) {
            /* камера занята потоком (или htd_host на libgrayscale_camera): не трогаем IMX681,
             * чтобы не сбивать экспозицию и FPS трекинга. Отдаём последний замер. */
            len = gray_probe(resp, sizeof(resp));
            if (len <= 0) len = g_last_probe_len > 0 ? snprintf(resp, sizeof(resp), "%s", g_last_probe)
                                       : snprintf(resp, sizeof(resp), "ERR busy\n");
        } else {
            len = do_probe(resp, sizeof(resp), 1);
            if (len > 0 && !strncmp(resp, "ALS ", 4) && (size_t)len < sizeof(g_last_probe)) {
                memcpy(g_last_probe, resp, (size_t)len + 1); g_last_probe_len = len;
            }
        }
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
    if (len > 0 && out_fd >= 0) {
        ssize_t wr = write(out_fd, resp, (size_t)len);
        (void)wr;
    }
    if (out_fd >= 0) close(out_fd);
    return len > 0 ? 0 : 1;
}
