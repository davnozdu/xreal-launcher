/* dpgdc - show DP on the lenses without Pilot by feeding the GDC chain Pilot
 * leaves running (VO low-delay + line buffer + GDC per eye).
 *
 * Pilot's own calls were captured with gdchook (gdc_templates.h):
 *   NRGdcInit(init[eye])  - warp @+0x21, mesh @+0x2d, weight @+0x39 (u64 phys)
 *   per frame, both eyes: NRGdcProcess(proc[eye], 0) with
 *     +0x0c w,h,strideY,strideU,strideV (taken from the frame),
 *     +0x44/+0x48/+0x4c u32 phys Y/U/V, +0xb9 u64 mesh phys,
 *     +0x89.. homography (identity in Pilot's static mode)
 * reset=0 only calls AR_MPI_GDC_ADV_Process (GDC stays started);
 * reset=1 = Stop + line buffer disable/enable + Process + ResetLineBufferPrs.
 *
 * Warp/mesh/weight contents were copied from Pilot's MMZ (gdcdump) into
 * /usrdata/opt/var/gdc/{warp,mesh,weight}{0,1}.bin; we put them into our own MMZ.
 *
 * env: SECS (default 30), RESET1 (first Process per eye with reset=1),
 *      HOLD (frames held before release, default 2), TMO (GetFrame ms, 100)
 */
#define _GNU_SOURCE
#include <arm_neon.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/futex.h>
#include <sys/syscall.h>

#include "gdc_templates.h"
#include "depth3d.h"
#include "dp_sharp.h"
#include "dp_still.h"

#define LIB "/lib/libdisplayservice.so"
#define OFF_GETFRAME 0x7928
#define OFF_FETCH 0x5d08
#define OFF_GOT_CTX 0x30fd8
#define GDCDIR "/usrdata/opt/var/gdc/"

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}
static uint32_t r32(const uint8_t *b, int o) { uint32_t v; memcpy(&v, b + o, 4); return v; }
static uint64_t r64(const uint8_t *b, int o) { uint64_t v; memcpy(&v, b + o, 8); return v; }
static void w32(uint8_t *b, int o, uint32_t v) { memcpy(b + o, &v, 4); }
static void w64(uint8_t *b, int o, uint64_t v) { memcpy(b + o, &v, 8); }

typedef int (*mmz_alloc_t)(uint64_t *, void **, const char *, const char *, uint32_t);

/* VO-synchronous feeding (Pilot's way): libdisplayservice calls ctx+0x11b8
 * cb(eye_is_vo0, event, info, 32) from the VO IRQ: event 1 = irq bit5,
 * 2 = bit0, 4 = bit6 (VO0 registers type 64, VO1 type 33). */
static volatile int cb_count[2][8];
static int (*g_proc)(const void *, int);
static uint8_t g_proc_tpl[2][256];
static volatile uint32_t g_cur[3];   /* phys Y/U/V of the newest DP frame */
static volatile uint32_t g_dims[5];
static volatile int g_have_frame, g_cb_mode, g_cb_event[2] = {-1, -1};
static volatile int cb_proc_err;
static uint32_t g_dummy_pa;
static uint32_t g_gray_uv_pa; /* 1024x540 0x80 chroma plane for 0-CPU E-Ink READING mode (no text rainbow) */
static volatile int g_app, g_app_gone;
static volatile uint32_t g_fmt = 2;   /* an app frame (launcher menu, player) is on screen */
/* Seqlock over g_cur/g_dims/g_fmt (odd while a writer updates them): the VO callbacks never
 * feed the GDC a torn frame (Y of the new frame with U/V or size of the old one). */
static volatile uint32_t g_fseq;
static void frame_wbegin(void) { g_fseq++; __sync_synchronize(); }
static void frame_wend(void) { __sync_synchronize(); g_fseq++; }
static void hdr_maps_clear(void);
static void set_dummy(void) {
    if (!g_dummy_pa) return;
    frame_wbegin();
    g_fmt = 2;
    g_dims[0] = 64; g_dims[1] = 36; g_dims[2] = 64; g_dims[3] = 32; g_dims[4] = 32;
    g_cur[0] = g_dummy_pa; g_cur[1] = g_dummy_pa + 2304; g_cur[2] = g_dummy_pa + 2880;
    frame_wend();
    g_have_frame = 1;
    hdr_maps_clear();   /* the previous frame owner may be alive or already freed */
}
/* Live GDC control: /tmp/gdc_h lines "eye mode m00 m01 m02 m10 m11 m12 m20 m21 m22"
 * (eye -1 = both).  Polled at 10 Hz by ctl_thread; vo_cb copies into the param. */
#include <pthread.h>
static volatile int g_hmode[2] = {-1, -1}, g_hupd[2];
static float g_h[2][9];
static volatile unsigned g_hseq;
static void *ctl_thread(void *arg) {
    (void)arg;
    char last[1024] = "";
    for (;;) {
        usleep(100000);
        FILE *f = fopen("/tmp/gdc_h", "r");
        if (!f) continue;
        char buf[1024]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
        if (!strcmp(buf, last)) continue;
        strcpy(last, buf);
        char *line = strtok(buf, "\n");
        while (line) {
            int e, m, u = 0; float h[9];
            if (sscanf(line, "%d %d %f %f %f %f %f %f %f %f %f %d", &e, &m, h, h + 1, h + 2, h + 3, h + 4, h + 5, h + 6, h + 7, h + 8, &u) >= 11)
                for (int k = 0; k < 2; k++) if (e < 0 || e == k) { memcpy(g_h[k], h, sizeof h); g_hmode[k] = m; g_hupd[k] = u; }
            line = strtok(NULL, "\n");
        }
        g_hseq++;
        printf("ctl: eye0 mode %d [%g %g %g; %g %g %g; %g %g %g]\n", g_hmode[0], g_h[0][0], g_h[0][1], g_h[0][2], g_h[0][3], g_h[0][4], g_h[0][5], g_h[0][6], g_h[0][7], g_h[0][8]);
    }
    return NULL;
}
/* Live warp-table edit (3DoF test): /tmp/gdc_w = "dx dy" pixels -> every matrix of the
 * 35x61 block table gets H' = T(dx,dy) * H (row0 += dx*row2, row1 += dy*row2). */
#define WARP_MATS (35 * 61)
#define WARP_RING 4
static float *g_warp_va[2][WARP_RING], *g_warp_base[2];
static uint64_t g_warp_pa[2][WARP_RING];
static uint32_t *g_warp_reg[2]; /* g_stGdcParam[eye] + 0xf4 (warp phys) */
static int g_warp_buf[2];
static int g_warp_n;
static int (*g_mmz_flush)(uint64_t, void *, uint32_t);
#include "depth_snapshot.h"
#include "depth_quality.h"
_Static_assert(DQ_SIZE == WARP_MATS, "GDC grid");
#include "depth_controls.h"
static _Atomic int controls[DC_COUNT];
static _Atomic int g_depth_bypass;
static float g_mesh[2][WARP_MATS * 2];   /* lens-corrected vertex positions, x y */
static int g_mesh_ok[2];
/* The table (61x35 matrices, 0.4 ms per eye with depth) was rebuilt 120 times a second even
 * with the head at rest. Keep the table on screen while the picture would move by less than
 * WARP_SKIP_PX anywhere since the last one BUILT (so small steps cannot add up) and nothing
 * else that goes into it has changed. */
#define WARP_SKIP_PX 0.15
static unsigned g_depth_gen;                 /* +1 for each latched depth map */
static unsigned g_warp_built[2], g_warp_kept[2];
static int warp_same(int e, const double T[9]) {
    static double last[2][9];
    static unsigned gen[2];
    static int key[2] = {-1, -1};
    int k = (depth_pair_valid ? 1 : 0) | (controls[DC_FILTER] << 1) | (g_depth_bypass ? 16 : 0) |
            (g_mesh_ok[e] ? 32 : 0) | (controls[DC_BORDER] << 6);
    int same = g_warp_reg[e] && k == key[e] && gen[e] == g_depth_gen;
    for (int c = 0; same && c < 4; c++) {
        double x = c & 1 ? 1920 : 0, y = c & 2 ? 1080 : 0;
        double w0 = last[e][6]*x + last[e][7]*y + last[e][8], w1 = T[6]*x + T[7]*y + T[8];
        if (!(w0 > 0.05 && w1 > 0.05)) { same = !memcmp(last[e], T, sizeof last[e]); break; }
        double dx = (T[0]*x + T[1]*y + T[2])/w1 - (last[e][0]*x + last[e][1]*y + last[e][2])/w0;
        double dy = (T[3]*x + T[4]*y + T[5])/w1 - (last[e][3]*x + last[e][4]*y + last[e][5])/w0;
        same = fabs(dx) < WARP_SKIP_PX && fabs(dy) < WARP_SKIP_PX;
    }
    if (same) { g_warp_kept[e]++; return 1; }
    memcpy(last[e], T, sizeof last[e]); key[e] = k; gen[e] = g_depth_gen;
    g_warp_built[e]++;
    return 0;
}
static void warp_apply_eye(int e, const double T[9]) {
    if (!g_warp_base[e] || g_warp_n < WARP_MATS * 9) return;
    if (warp_same(e, T)) return;
    int nb = g_warp_reg[e] ? ((g_warp_buf[e] + 1) % WARP_RING) : 0;
    float *dst = g_warp_va[e][nb];
    if (!dst) return;
    float t0 = (float)T[0], t1 = (float)T[1], t2 = (float)T[2];
    float t3 = (float)T[3], t4 = (float)T[4], t5 = (float)T[5];
    float t6 = (float)T[6], t7 = (float)T[7], t8 = (float)T[8];
    int affine = (t6 == 0.0f && t7 == 0.0f && t8 == 1.0f);
    int quality = depth_pair_valid && controls[DC_FILTER] && !g_depth_bypass;
    float border = quality ? (float)controls[DC_BORDER] : 0;
    const float *ts = depth_pair_valid && !quality ? depth_pair : NULL;
    float *table = dst;
    const float *b = g_warp_base[e];
    if (affine && t1 == 0.0f && t3 == 0.0f) {
        /* Fastest path (CONV=28): T = [t0 0 t2; 0 t4 t5; 0 0 1], NEON in cached MMZ (~0.1 ms) */
        float32x4_t vt0 = vdupq_n_f32(t0), vt2 = vdupq_n_f32(t2);
        float32x4_t vt4 = vdupq_n_f32(t4), vt5 = vdupq_n_f32(t5);
        for (int m = 0; m < WARP_MATS; m++, b += 9, dst += 9) {
            float add2 = ts ? ((e == 0 ? -ts[m] : ts[m]) * b[8]) : 0.0f;
            float32x4_t r0 = vld1q_f32(b + 0);
            float32x4_t r1 = vld1q_f32(b + 3);
            float32x4_t r2 = {b[6], b[7], b[8], 0.0f};
            float32x4_t o0 = vmlaq_f32(vmulq_f32(r0, vt0), r2, vt2);
            float32x4_t o1 = vmlaq_f32(vmulq_f32(r1, vt4), r2, vt5);
            dst[0] = vgetq_lane_f32(o0, 0); dst[1] = vgetq_lane_f32(o0, 1); dst[2] = vgetq_lane_f32(o0, 2) + add2;
            dst[3] = vgetq_lane_f32(o1, 0); dst[4] = vgetq_lane_f32(o1, 1); dst[5] = vgetq_lane_f32(o1, 2);
            dst[6] = b[6]; dst[7] = b[7]; dst[8] = b[8];
        }
    } else if (affine) {
        for (int m = 0; m < WARP_MATS; m++, b += 9, dst += 9) {
            float add2 = ts ? ((e == 0 ? -ts[m] : ts[m]) * b[8]) : 0.0f;
            dst[0] = t0 * b[0] + t1 * b[3] + t2 * b[6];
            dst[1] = t0 * b[1] + t1 * b[4] + t2 * b[7];
            dst[2] = t0 * b[2] + t1 * b[5] + t2 * b[8] + add2;
            dst[3] = t3 * b[0] + t4 * b[3] + t5 * b[6];
            dst[4] = t3 * b[1] + t4 * b[4] + t5 * b[7];
            dst[5] = t3 * b[2] + t4 * b[5] + t5 * b[8];
            dst[6] = b[6]; dst[7] = b[7]; dst[8] = b[8];
        }
    } else {
        for (int m = 0; m < WARP_MATS; m++, b += 9, dst += 9) {
            float add2 = ts ? ((e == 0 ? -ts[m] : ts[m]) * b[8]) : 0.0f;
            dst[0] = t0 * b[0] + t1 * b[3] + t2 * b[6];
            dst[1] = t0 * b[1] + t1 * b[4] + t2 * b[7];
            dst[2] = t0 * b[2] + t1 * b[5] + t2 * b[8] + add2;
            dst[3] = t3 * b[0] + t4 * b[3] + t5 * b[6];
            dst[4] = t3 * b[1] + t4 * b[4] + t5 * b[7];
            dst[5] = t3 * b[2] + t4 * b[5] + t5 * b[8];
            dst[6] = t6 * b[0] + t7 * b[3] + t8 * b[6];
            dst[7] = t6 * b[1] + t7 * b[4] + t8 * b[7];
            dst[8] = t6 * b[2] + t7 * b[5] + t8 * b[8];
        }
    }
    if (quality) {
        if (g_mesh_ok[e])
            depth_warp_mesh(table, g_mesh[e], depth_pair, e ? 1.f : -1.f, border);
        else for (int m=0; m<WARP_MATS; ++m)
            depth_warp_plane(table + 9*m, depth_pair, m, e ? 1.f : -1.f, border);
    }
    if (g_mmz_flush) g_mmz_flush(g_warp_pa[e][nb], g_warp_va[e][nb], (uint32_t)(WARP_MATS * 9 * sizeof(float)));
    __sync_synchronize();
    if (g_warp_reg[e]) {
        *g_warp_reg[e] = (uint32_t)g_warp_pa[e][nb];
        g_warp_buf[e] = nb;
    }
}
static void warp_apply(const double T[2][9]) {
    warp_apply_eye(0, T[0]);
    warp_apply_eye(1, T[1]);
}
/* 3DoF: pose from /dev/shm/xreal_pose (phost POSED).  Display pixel p shows the
 * world-locked virtual-screen pixel s = A * M^T * A^-1 * p, M = R_now^T * R_ref,
 * A = [f 0 -cx; 0 -f -cy; 0 0 -1] (camera looks along -Z, Y up).  The table maps
 * display -> source, so every matrix becomes T * H (T also carries zoom / shift).
 * Control /tmp/gdc_w: "dx dy [zoom [f [sx sy sz]]]"; touch /tmp/pose_recenter. */
#include <math.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <signal.h>
#include "xreal_pose.h"
#include "xreal_screen_az.h"
#include "xreal_vis_drift.h"
#include "xreal_frame.h"
#include "dp_pos.h"
#include "dp_wide.h"
#include "dp_lying.h"
#include "dp_center.h"
#include <sys/prctl.h>

/* Publish the latest live DP frame physical addresses into /dev/shm/xreal_dp_frame
 * so screenshot tools (xreal-cap) can read it via AR_MPI_SYS_Mmap without touching
 * libdisplayservice.so or disturbing the 120 Hz GDC loop. */
static struct xreal_frame_shm *g_dp_shm = NULL;
static void dp_shm_publish(uint32_t w, uint32_t h, uint32_t sy, uint32_t sc,
                           uint32_t pay, uint32_t pau, uint32_t pav, uint32_t frame) {
    if (!g_dp_shm) {
        int fd = open("/dev/shm/xreal_dp_frame", O_RDWR | O_CREAT, 0666);
        if (fd >= 0) {
            if (ftruncate(fd, 4096) == 0) {
                void *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (m != MAP_FAILED) {
                    g_dp_shm = (struct xreal_frame_shm *)m;
                    memset(g_dp_shm, 0, sizeof(*g_dp_shm));
                    g_dp_shm->magic = XREAL_FRAME_MAGIC;
                    g_dp_shm->pid = getpid();
                }
            }
            close(fd);
        }
        if (!g_dp_shm) return;
    }
    g_dp_shm->seq++;
    __sync_synchronize();
    g_dp_shm->pid = getpid();
    g_dp_shm->active = 1;
    g_dp_shm->w = w;
    g_dp_shm->h = h;
    g_dp_shm->stride_y = sy;
    g_dp_shm->stride_c = sc;
    g_dp_shm->pa_y = pay;
    g_dp_shm->pa_u = pau;
    g_dp_shm->pa_v = pav;
    g_dp_shm->frame = frame;
    g_dp_shm->fmt = 2;
    __sync_synchronize();
    g_dp_shm->seq++;
}
static double g_ctl_dx, g_ctl_dy, g_zoom = 1.0, g_f = 2486.0, g_sgn[3] = {1, 1, 1};
static int g_3dof, g_conv;
static double g_tau = 1.2;
static double g_dist_m = 4.0;   /* virtual screen distance (Pilot default 4 m = the captured tables) */
static double g_disp_sign = 1;   /* smooth follow time constant, s (0 = world-locked) */
static void qmat(const double q[4], double R[9]) { /* x y z w -> rotation matrix */
    double x = q[0], y = q[1], z = q[2], w = q[3];
    R[0] = 1 - 2 * (y * y + z * z); R[1] = 2 * (x * y - w * z);     R[2] = 2 * (x * z + w * y);
    R[3] = 2 * (x * y + w * z);     R[4] = 1 - 2 * (x * x + z * z); R[5] = 2 * (y * z - w * x);
    R[6] = 2 * (x * z - w * y);     R[7] = 2 * (y * z + w * x);     R[8] = 1 - 2 * (x * x + y * y);
}
static void mul3(const double *a, const double *b, double *o) {
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) o[i * 3 + j] = a[i * 3] * b[j] + a[i * 3 + 1] * b[3 + j] + a[i * 3 + 2] * b[6 + j];
}
static void build_T(const double *Mt /* M^T or NULL */, double T[9]) {
    const double cx = 960, cy = 540, f = g_f;
    double A[9] = {f, 0, -cx, 0, -f, -cy, 0, 0, -1};
    double Ai[9] = {1 / f, 0, -cx / f, 0, -1 / f, cy / f, 0, 0, -1};
    double I[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}, t1[9], R[9];
    mul3(A, Mt ? Mt : I, t1); mul3(t1, Ai, R);
    /* zoom about centre in source space + manual shift: Z = [1/z 0 cx(1-1/z)+dx; ...] */
    double iz = 1.0 / g_zoom;
    double Z[9] = {iz, 0, cx * (1 - iz) + g_ctl_dx, 0, iz, cy * (1 - iz) + g_ctl_dy, 0, 0, 1};
    mul3(Z, R, T);
}
/* phost (stock 3DoF over libimu) runs only while head follow is on: with follow off the
 * IMU is not used at all and stopping phost lets the sensors power down. */
static int g_follow = 1;
/* VR head tracking for a player on the host (mpv-xreal-vr-player): while a client keeps
 * subscribing over UDP (posecast_thread), the IMU runs whatever follow_mode says and the
 * picture stays head-locked - the host renders the head rotation itself. */
static volatile int g_vr_cast = 0;
static volatile uint32_t g_recenter_count = 0; /* user recenters (/tmp/pose_recenter), sent to the VR client */
static pid_t g_phost = 0;
/* While only the launcher menu is on screen (follow mode, not anchor) the menu is drawn
 * head-locked and phost runs as a tap detector only (TAPONLY): no EKF, no 1 kHz pose
 * queries. Leaving the menu restarts phost with full 3DoF (and recenters).
 * touch /usrdata/opt/var/pose-menu-full to keep full 3DoF in the menu. */
static int g_phost_taponly = 0;
static volatile int g_pose_taponly = 0;
static void phost_start(int taponly) {
    if (g_phost > 0) return;
    /* Keep the shm file: the launcher (temple taps) and xreal_als map it once and never
     * reopen, so unlinking it here left them reading a deleted copy after every phost
     * restart (taps lost after the first menu switch). Mark the old pose stale instead;
     * the new phost continues the tap sequence. */
    {
        int fd = open("/dev/shm/xreal_pose", O_RDWR);
        if (fd >= 0) {
            struct xreal_pose_shm *o = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            close(fd);
            if (o != MAP_FAILED) {
                o->seq++; __sync_synchronize();
                o->valid = 0; o->packets = 0;
                __sync_synchronize(); o->seq++;
                munmap((void *)o, 4096);
            }
        }
    }
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open("/tmp/posed.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
        setenv("LIVE", "1", 1); setenv("POSED", "1", 1);
        setenv("PRED_MS", getenv("PRED_MS") ? getenv("PRED_MS") : "12", 1);
        if (taponly) setenv("TAPONLY", "1", 1); else unsetenv("TAPONLY");
        execl("/usrdata/opt/phost/phost", "phost", "0", "1", (char *)NULL);
        _exit(127);
    }
    if (pid > 0) { g_phost = pid; g_phost_taponly = taponly; printf("3dof: phost started pid %d%s\n", (int)pid, taponly ? " (taps only, menu)" : ""); }
}
static void phost_stop(void) {
    if (g_phost <= 0) return;
    kill(g_phost, SIGTERM);
    for (int i = 0; i < 30 && waitpid(g_phost, NULL, WNOHANG) == 0; i++) usleep(50000);
    if (waitpid(g_phost, NULL, WNOHANG) == 0) { kill(g_phost, SIGKILL); waitpid(g_phost, NULL, 0); }
    printf("3dof: phost stopped (IMU off)\n");
    g_phost = 0;
}
/* Vsync-locked 3DoF state: pose_thread manages phost/config/recenter, while vo_cb
 * reads the freshest quaternion from /dev/shm/xreal_pose right on the 120 Hz VO IRQ
 * and updates each eye's warp table right before NRGdcProcess (0 phase beat, 0 tearing). */
static struct xreal_pose_shm *volatile g_pose_shm = NULL;
static struct xreal_vis_drift_shm *volatile g_vis_drift_shm = NULL;
static volatile int g_pose_recenter_req = 1;
/* dp_6dof=1: the anchored screen also answers to the head's position (sixd). */
static volatile int g_dp_6dof = 0;
static struct xreal_pos_shm *volatile g_pos_shm = NULL;
static struct pos_view g_pos_view;
static double g_pos_k = 1.0;    /* distance to the screen now / Screen Distance */
static volatile int g_anchor_lock = 0; /* 1 when /tmp/anchor_lock exists (e.g. keyboard open) */
static volatile int g_static_dirty = 1;
static double g_vsync_TT[2][9];
static int g_vsync_TT_valid = 0;
static double g_pred_ms = 0.0; /* disabled by default: phost uses native libnr_perception PRED_MS */
static volatile int g_warp_phase = 0; /* 0 = right before NRGdcProcess with 4-buffer ring, 1..8 = on vo1 event 2 #phase */
static int g_vo1_ev2 = 0;
/* DP-only image profiles (0=WORK, 1=READING, 2=E-INK, 3=CINEMA, 4=GAMING) + HDR Boost + Virtual Loupe */
static volatile int g_dp_profile = 0;
static volatile int g_dp_hdr = 0;
static volatile int g_app_pid = 0;  /* producer of the app frames (menu, player, ...) */
static volatile int g_color_tone = 0; /* 0 factory, 1 cool (~8000K), 2 cold (~10000K) */
static volatile int g_dp_profile_dirty = 1;
static volatile int g_dp_active_display = 0; /* 1 only when DP is live on screen (not paused, not app) */
static volatile double g_loupe_target = 1.0; /* 1.0..2.5 via /tmp/dp_zoom */
static double g_loupe_cur = 1.0;

/* 3D films (dp_3d in the launcher config): 0 = off, 1 = side-by-side, 2 = top-bottom
 * (half resolution per eye, the usual "Half-SBS" / "Half-OU" files). Each eye gets its
 * own half of the DP frame, zero copy: method 0 points the GDC input at the half
 * (address offset + half width/height, out of range stays black), method 1 keeps the
 * whole frame and moves the half inside the warp table (fallback if the GDC refuses
 * an unaligned chroma address). The warp table then stretches the half back to 16:9.
 * Only for live DP frames: the launcher menu and app frames stay 2D. */
static volatile int g_dp_3d = 0, g_dp_3d_swap = 0, g_dp_3d_method = 0;
/* Depth 3D (2D->3D) computed in the shell: the NPU depth model + two-eye warp are fed
 * to the GDC like any other source frame. Works for app frames (player) and live DP. */
static _Atomic unsigned depth_applied;
static _Atomic int g_depth3d, g_depth_model, g_depth_invert;
static void *(*g_depth_mmap)(uint64_t, uint32_t);

static int (*g_depth_munmap)(void *, uint32_t);
/* 3D Depth (dp_3d_depth, display px, + = whole scene further away): horizontal image
 * translation of the two halves, the usual comfort control. It moves the scene in depth
 * without changing the amount of depth: fixes scenes that pop out too far, or a background
 * that makes the eyes diverge. */
static volatile int g_dp_3d_depth = 0;
static int g_s3d_cur = 0;   /* stereo layout baked into g_vsync_TT */
static volatile int g_auto_center = 1;               /* 0 off, 1 soft, 2 fast: see dp_center.h */
static volatile int g_lying_mode = 1;                /* see dp_lying.h */
static volatile int g_dp_wide, g_dp_mini, g_night;   /* see dp_wide.h */
static int g_wide_cur, g_mini_cur;                   /* what the warp table on screen was built for */
static int wide_now(void) { return !g_app && wide_is(g_dp_wide, g_dims[0], g_dims[1]); }
static int stereo_now(void) {
    if (wide_now()) return 0;
    if (!g_app && g_dims[0] >= 3000 && g_dims[1] >= 360) return 3; /* Full-SBS (3840x1080 -> 2x1920x1080) */
    return (!g_app && g_dims[0] >= 640 && g_dims[1] >= 360) ? g_dp_3d : 0;
}
static int eye_is_right(int e) { return (e == 1) != (g_dp_3d_swap != 0); }

static void compute_stereo_T(const double T[9], double TT[2][9]) {
    /* 2D: the screen distance moves the screen's stereo plane. 3D: the film's zero-parallax
     * plane stays at 4 m (the captured optics; where the eyes focus) so the film's own depth
     * does not fight the lens focus; Screen Distance then only changes the screen size. */
    double d = (g_s3d_cur || depth_pair_valid) ? 0.0 : g_disp_sign * (80.06 / (g_dist_m * g_pos_k) - 80.06 / 4.0);
    double hit = g_s3d_cur ? g_dp_3d_depth / 2.0 : 0.0;
    for (int e = 0; e < 2; e++) {
        /* content right for the left eye: source x - d; depth > 0 moves the left eye's
         * picture left and the right eye's right (uncrossed = further) */
        double sh = e == 0 ? -d + hit : d - hit;
        for (int j = 0; j < 9; j++) TT[e][j] = T[j];
        for (int j = 0; j < 3; j++) TT[e][j] += sh * T[6 + j];
        if (g_s3d_cur == 1 || g_s3d_cur == 2) {
            /* source' = S * source: halve one axis, method 1 also adds the half's offset.
             * Full-SBS (3) already has full 1920x1080 per eye, so scale stays 1.0. */
            int r = g_s3d_cur == 1 ? 0 : 1;
            double off = 0;
            if (g_dp_3d_method == 1 && eye_is_right(e)) off = r == 0 ? g_dims[0] / 2.0 : g_dims[1] / 2.0;
            for (int j = 0; j < 3; j++) TT[e][r * 3 + j] = 0.5 * TT[e][r * 3 + j] + off * TT[e][6 + j];
        }
    }
}

/* R, Rref: head and screen, columns = X right, Y gaze, Z up. The screen's gaze axis in head axes. */
static void screen_az_publish(const double *R, const double *Rref) {
    static struct xreal_screen_az *sh;
    static int tried;
    if (!sh) {
        if (tried) return;
        tried = 1;
        int fd = open(XREAL_SCREEN_AZ_PATH, O_RDWR | O_CREAT, 0644);
        if (fd < 0) return;
        void *m = ftruncate(fd, 4096) == 0 ? mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
        close(fd);
        if (m == MAP_FAILED) return;
        sh = m;
    }
    double x = R[0] * Rref[1] + R[3] * Rref[4] + R[6] * Rref[7];
    double y = R[1] * Rref[1] + R[4] * Rref[4] + R[7] * Rref[7];
    if (x * x + y * y > 0.04) { /* screen straight above or below: keep the last angle */
        float az = (float)(atan2(x, y) * 180.0 / M_PI);
        __atomic_store(&sh->az_deg, &az, __ATOMIC_RELAXED);
    }
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    __atomic_store_n(&sh->mono_ns, (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec, __ATOMIC_RELEASE);
}

static void vsync_pose_update(int eye) {
    if (!g_3dof) return;
    {
        int s = stereo_now();
        if (s != g_s3d_cur) { g_s3d_cur = s; g_static_dirty = 1; }
        int wd = wide_now(), mi = !g_app && !wd && g_dp_active_display ? g_dp_mini : 0;
        if (wd != g_wide_cur) { g_wide_cur = wd; g_static_dirty = 1; if (wd) g_pose_recenter_req = 1; }
        if (mi != g_mini_cur) { if (!mi) g_pose_recenter_req = 1; g_mini_cur = mi; g_static_dirty = 1; }
    }
    if (eye == 0 && depth_latch()) {
        g_static_dirty = 1;
        g_depth_gen++;
        if (depth_pair_valid) depth_applied++;
    }
    /* tables are built for a 1920x1080 source: shift to the middle of a larger one */
    double wide_dx = g_wide_cur ? g_dims[0] / 2.0 - 960 : 0, wide_dy = g_wide_cur ? g_dims[1] / 2.0 - 540 : 0;
    if (!g_follow || g_vr_cast || g_pose_taponly || g_mini_cur) {
        if (g_static_dirty) {
            double T[9];
            if (g_mini_cur) mini_T(g_mini_cur, T); else build_T(NULL, T);
            T[2] += wide_dx; T[5] += wide_dy;
            compute_stereo_T(T, g_vsync_TT);
            g_vsync_TT_valid = 1;
            g_static_dirty = 0;
            warp_apply(g_vsync_TT);
        }
        return;
    }
    if (eye == 0) {
        struct xreal_pose_shm *sh = g_pose_shm;
        if (!sh) return;
        double q[4]; uint64_t mono_ns = 0; uint32_t s1, s2; int tries = 0;
        do {
            s1 = sh->seq; __sync_synchronize();
            for (int i = 0; i < 4; i++) q[i] = sh->q[i];
            mono_ns = sh->mono_ns;
            __sync_synchronize(); s2 = sh->seq;
        } while ((s1 != s2 || (s1 & 1)) && ++tries < 8);
        if (tries >= 8 || !sh->valid || sh->packets < 3000) return;

        static double Rref[9];
        static int have_ref = 0;
        static double last_slerp_t = 0;
        static double prev_q[4] = {0, 0, 0, 1};
        static uint64_t prev_mono = 0;
        static double omega[3] = {0, 0, 0};
        static double anchor_prev_R[9];
        static int anchor_have_prev = 0;
        static double anchor_still_s = 0.0;
        static struct center cen;
        double glide_f = 0;                 /* part of the way an automatic glide covers in this frame */

        /* Estimate smoothed angular velocity (rad/s) for latency prediction */
        if (prev_mono > 0 && mono_ns > prev_mono) {
            double dt = (double)(mono_ns - prev_mono) * 1e-9;
            if (dt > 0.001 && dt < 0.05) {
                /* dq = prev_q^-1 * q */
                double px = prev_q[0], py = prev_q[1], pz = prev_q[2], pw = prev_q[3];
                double dqx = pw * q[0] - px * q[3] - py * q[2] + pz * q[1];
                double dqy = pw * q[1] + px * q[2] - py * q[3] - pz * q[0];
                double dqz = pw * q[2] - px * q[1] + py * q[0] - pz * q[3];
                double dqw = pw * q[3] + px * q[0] + py * q[1] + pz * q[2];
                if (dqw < 0) { dqx = -dqx; dqy = -dqy; dqz = -dqz; }
                double wx = 2.0 * dqx / dt, wy = 2.0 * dqy / dt, wz = 2.0 * dqz / dt;
                /* EMA smoothing avoids amplifying tiny IMU noise while tracking fast turns */
                omega[0] += (wx - omega[0]) * 0.45;
                omega[1] += (wy - omega[1]) * 0.45;
                omega[2] += (wz - omega[2]) * 0.45;
            } else {
                omega[0] = omega[1] = omega[2] = 0;
            }
        }
        memcpy(prev_q, q, sizeof q);
        prev_mono = mono_ns;

        if (g_pred_ms > 0.0) {
            struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
            uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
            double age = (mono_ns > 0 && now_ns > mono_ns) ? (double)(now_ns - mono_ns) * 1e-9 : 0.0;
            if (age > 0.02) age = 0.02;
            double tp = age + g_pred_ms * 1e-3;
            double dx = 0.5 * omega[0] * tp, dy = 0.5 * omega[1] * tp, dz = 0.5 * omega[2] * tp;
            double ang = sqrt(dx * dx + dy * dy + dz * dz);
            if (ang > 1e-6 && ang < 0.35) {
                double s = sin(ang) / ang, c = cos(ang);
                double px = dx * s, py = dy * s, pz = dz * s, pw = c;
                /* q_pred = q * dq_pred */
                double nx = q[3] * px + q[0] * pw + q[1] * pz - q[2] * py;
                double ny = q[3] * py - q[0] * pz + q[1] * pw + q[2] * px;
                double nz = q[3] * pz + q[0] * py - q[1] * px + q[2] * pw;
                double nw = q[3] * pw - q[0] * px - q[1] * py - q[2] * pz;
                double inv = 1.0 / sqrt(nx * nx + ny * ny + nz * nz + nw * nw);
                q[0] = nx * inv; q[1] = ny * inv; q[2] = nz * inv; q[3] = nw * inv;
            }
        }

        /* Visual-inertial yaw anti-drift (from xreal_als --daemon via /dev/shm/xreal_vis_drift):
         * continuously cancels gyro yaw bias in BOTH Anchor and Follow modes, and gently
         * pulls residual yaw error back to visual lock in Anchor mode.
         *  - the bias is integrated without a cap (a cap made the correction stop after a
         *    few minutes of a long film and the drift came back);
         *  - a bias not confirmed by the camera for VIS_STALE_S stops being integrated
         *    (bias changes with temperature; auto-brightness off = no more probes);
         *  - the residual glides in with a ~1.5 s time constant (xreal_als already limits
         *    one probe to 0.5 deg), so the screen never jumps. */
        {
#define VIS_STALE_S 600.0
#define VIS_ERR_TAU_S 1.5
            static double vis_yaw_int = 0.0;
            static double vis_yaw_err = 0.0;
            static double vis_yaw_err_base = 0.0;
            static uint64_t vis_prev_mono = 0;
            static int vis_have_err = 0;
            struct xreal_vis_drift_shm *vd = g_vis_drift_shm;
            double rate = 0.0, err_acc = 0.0;
            uint64_t acc_mono = 0;
            int vd_ok = 0;
            if (vd && vd->magic == XREAL_VIS_DRIFT_MAGIC) {
                uint32_t vs1, vs2, valid = 0;
                int vt = 0;
                do {
                    vs1 = vd->seq; __sync_synchronize();
                    valid = vd->valid;
                    rate = vd->yaw_bias_rate;
                    err_acc = vd->yaw_err_accum;
                    acc_mono = vd->accept_mono_ns;
                    __sync_synchronize(); vs2 = vd->seq;
                } while ((vs1 != vs2 || (vs1 & 1)) && ++vt < 4);
                if (vt < 4 && valid && fabs(rate) <= 0.005 && fabs(err_acc) <= M_PI) vd_ok = 1;
                if (vd_ok) {
                    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
                    uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
                    if (acc_mono == 0 || now_ns < acc_mono || (double)(now_ns - acc_mono) * 1e-9 > VIS_STALE_S)
                        rate = 0.0; /* stale: keep what is integrated, stop adding */
                }
            }
            if (!have_ref || g_pose_recenter_req) {
                vis_yaw_int = 0.0;
                vis_yaw_err = err_acc;
                vis_yaw_err_base = err_acc;
                vis_have_err = vd_ok;
                vis_prev_mono = mono_ns;
            } else if (vd_ok && !vis_have_err) {
                /* daemon (re)appeared: re-base so the correction already applied stays put */
                vis_yaw_err_base = err_acc - (vis_yaw_err - vis_yaw_err_base);
                vis_yaw_err = err_acc;
                vis_have_err = 1;
                vis_prev_mono = mono_ns;
            } else if (vd_ok && vis_prev_mono > 0 && mono_ns > vis_prev_mono) {
                double vdt = (double)(mono_ns - vis_prev_mono) * 1e-9;
                if (vdt > 0.0 && vdt < 0.05) {
                    vis_yaw_int = remainder(vis_yaw_int + rate * vdt, 2.0 * M_PI);
                    if (g_follow == 2) {
                        double target = vis_yaw_err + remainder(err_acc - vis_yaw_err, 2.0 * M_PI);
                        vis_yaw_err += (target - vis_yaw_err) * (1.0 - exp(-vdt / VIS_ERR_TAU_S));
                    }
                }
                vis_prev_mono = mono_ns;
            } else {
                if (!vd_ok) vis_have_err = 0; /* daemon gone / reset: freeze, re-base on return */
                vis_prev_mono = mono_ns;
            }
            double total_corr = vis_yaw_int + ((g_follow == 2) ? (vis_yaw_err - vis_yaw_err_base) : 0.0);
            if (fabs(total_corr) > 1e-6) {
                double sy = sin(-0.5 * total_corr), cy = cos(-0.5 * total_corr);
                double nx = cy * q[0] + sy * q[2];
                double ny = cy * q[1] + sy * q[3];
                double nz = cy * q[2] - sy * q[0];
                double nw = cy * q[3] - sy * q[1];
                q[0] = nx; q[1] = ny; q[2] = nz; q[3] = nw;
            }
        }

        q[0] *= g_sgn[0]; q[1] *= g_sgn[1]; q[2] *= g_sgn[2];
        double R[9]; qmat(q, R);
        {   /* The IMU sits pitched in the One Pro frame: sitting upright and looking straight
             * its +Y points ~58 deg below the horizon (measured: a head turn is a rotation
             * about IMU (0, 0.86, -0.51)). Turn the IMU frame up by that angle about +X so
             * +Y is the gaze and +Z the head's up; without it half of every head turn was
             * read as roll (dropped) and the anchored screen followed the head by half.
             * MOUNT_DEG overrides it (0 = the old behaviour). */
            static double mc = -2, ms;
            if (mc < -1) {
                double md = getenv("MOUNT_DEG") ? atof(getenv("MOUNT_DEG")) : 58.0;
                mc = cos(md * M_PI / 180.0); ms = sin(md * M_PI / 180.0);
            }
            for (int i = 0; i < 3; i++) {
                double y = R[i * 3 + 1], z = R[i * 3 + 2];
                R[i * 3 + 1] = mc * y + ms * z;
                R[i * 3 + 2] = -ms * y + mc * z;
            }
        }
        int pos_recenter = !have_ref || g_pose_recenter_req;
        if (!have_ref || g_pose_recenter_req) {
            memcpy(Rref, R, sizeof R);
            have_ref = 1;
            last_slerp_t = 0;
            anchor_still_s = 0.0;
            center_reset(&cen);
            g_pose_recenter_req = 0;
        }
        /* In Anchor mode the screen centres itself (auto_center, dp_center.h): a rest off the screen
         * starts a soft glide, the sooner the further away; a look into a corner of the screen or a glance at
         * a phone or the keyboard must not move it; smaller offsets are taken back unnoticed.
         * Disabled while g_anchor_lock is active (e.g. on-screen keyboard). */
        if (g_follow == 2 && !g_anchor_lock) {
            struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
            double now = ts.tv_sec + ts.tv_nsec * 1e-9;
            double dt = last_slerp_t > 0 ? now - last_slerp_t : 0.008333;
            last_slerp_t = now;
            if (dt <= 0 || dt > 0.1) dt = 0.008333;

            double Rrt[9], D[9];
            for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) Rrt[i * 3 + j] = Rref[j * 3 + i];
            mul3(Rrt, R, D);
            /* Decompose gaze offset in display frame (Mt = P*D*P^T for conv&4, else D). The total
             * angle is not a trigger: it counts head roll, which does not move the gaze. */
            double gx = (g_conv & 4) ? -D[1] : D[2];
            double gy = (g_conv & 4) ? -D[7] : D[5];
            double gz = (g_conv & 4) ?  D[4] : D[8];
            double ang_h = (gz > 0.001) ? atan2(fabs(gx), gz) : 1.57;
            double ang_v = (gz > 0.001) ? atan2(fabs(gy), gz) : 1.57;
            double hold = 0; int out_of_view = 0;
            static struct lying lie;
            if (g_lying_mode) {
                struct xreal_pos_shm *ps = g_pos_shm;       /* one aligned float: no seqlock needed */
                int yk = ps && g_dp_6dof && ps->valid && now - ps->mono_ns * 1e-9 < 0.2;
                if (lying_step(&lie, R[4], R[3], yk ? ps->p[1] : 0, yk, yk ? ps->epoch : 0, dt)) {
                    printf("3dof: %s\n", lie.on ? "lying down" : "sitting up");
                    center_glide_start(&cen, R, Rref, 2.0); anchor_still_s = 0; anchor_have_prev = 0;
                }
            } else lie.on = 0;
            if (lie.on && gz > 0.15) {
                double up = (g_conv & 4) ? D[7] : -D[5];
                hold = lying_hold(ang_h, atan2(up, gz), g_wide_cur ? wide_dx / g_f : 0, g_wide_cur ? wide_dy / g_f : 0);
                out_of_view = hold > 0;
            }
            int ac = g_auto_center;
            const struct center_cfg *cc = &k_center[ac == 2];
            if (!lie.on) {
                hold = ac ? center_hold_gaze(cc, gx, gy, gz, (960 + wide_dx) * g_zoom / g_f, (540 + wide_dy) * g_zoom / g_f) : 0;
                out_of_view = hold > 0;
            }

            if (!cen.gliding) {
                if (out_of_view) {
                    if (anchor_still_s == 0.0 || !anchor_have_prev) {
                        memcpy(anchor_prev_R, R, sizeof R);
                        anchor_have_prev = 1;
                        anchor_still_s = dt / hold;       /* share of the wait: seconds in a corner count little further out */
                    } else {
                        /* Angle from the start of the hold (ignores micro-jitter / gyro noise) */
                        double Rpt[9], Dp[9];
                        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) Rpt[i * 3 + j] = anchor_prev_R[j * 3 + i];
                        mul3(Rpt, R, Dp);
                        double cp = (Dp[0] + Dp[4] + Dp[8] - 1.0) * 0.5; if (cp > 1) cp = 1; if (cp < -1) cp = -1;
                        double drift = acos(cp);
                        if (drift < (hold <= cc->far_hold ? 0.26 : 0.12)) { /* 7 deg cone; 15 deg when the screen is out of sight anyway */
                            anchor_still_s += dt / hold;
                            if (anchor_still_s >= 1) {
                                center_glide_start(&cen, R, Rref, lie.on ? 2.0 : cc->glide);
                                anchor_still_s = 0.0;
                                anchor_have_prev = 0;
                                printf("3dof: anchor auto-recenter (H=%.0f V=%.0f deg)\n",
                                       ang_h * 57.2958, ang_v * 57.2958);
                            }
                        } else {
                            /* still turning head: restart hold from current orientation */
                            memcpy(anchor_prev_R, R, sizeof R);
                            anchor_still_s = 0.0;
                        }
                    }
                } else {
                    anchor_still_s = 0.0;
                    anchor_have_prev = 0;
                }
            }
            if (cen.gliding) glide_f = center_glide(&cen, R, Rref, dt);
            else if (ac && !lie.on && !g_wide_cur && !out_of_view) center_drift(&cen, cc, R, Rref, dt);
            else cen.have = 0;
        }
        if (g_follow == 1 && !g_anchor_lock && g_tau > 0) {
            struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
            double now = ts.tv_sec + ts.tv_nsec * 1e-9;
            double dt = last_slerp_t > 0 ? now - last_slerp_t : 0;
            last_slerp_t = now;
            if (dt > 0.1) dt = 0.008333;
            double a = 1 - exp(-dt / g_tau);
            double Rrt[9], D[9];
            for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) Rrt[i * 3 + j] = Rref[j * 3 + i];
            mul3(Rrt, R, D);
            double c = (D[0] + D[4] + D[8] - 1) / 2; if (c > 1) c = 1; if (c < -1) c = -1;
            double ang = acos(c);
            if (ang > 1e-6) {
                double ax = D[7] - D[5], ay = D[2] - D[6], az = D[3] - D[1], n2 = sqrt(ax * ax + ay * ay + az * az);
                if (n2 > 1e-9) {
                    ax /= n2; ay /= n2; az /= n2;
                    double t = ang * a, ct = cos(t), st = sin(t), vt = 1 - ct;
                    double S[9] = {ct + ax * ax * vt, ax * ay * vt - az * st, ax * az * vt + ay * st,
                                   ay * ax * vt + az * st, ct + ay * ay * vt, ay * az * vt - ax * st,
                                   az * ax * vt - ay * st, az * ay * vt + ax * st, ct + az * az * vt};
                    double nr[9]; mul3(Rref, S, nr); memcpy(Rref, nr, sizeof nr);
                }
            }
        }
        if (eye == 0) screen_az_publish(R, Rref);
        double Rt[9], M[9], Mt[9];
        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) Rt[i * 3 + j] = R[j * 3 + i];
        if (g_conv & 1) { double Rrt[9]; for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) Rrt[i * 3 + j] = Rref[j * 3 + i]; mul3(R, Rrt, M); }
        else mul3(Rt, Rref, M);
        if (g_conv & 4) {
            static const double P[9] = {1, 0, 0, 0, 0, 1, 0, -1, 0};
            double t1[9], Pt[9]; for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) Pt[i * 3 + j] = P[j * 3 + i];
            mul3(P, M, t1); mul3(t1, Pt, M);
        }
        if (g_conv & 2) { double t[9]; memcpy(t, M, sizeof t); for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) M[i * 3 + j] = t[j * 3 + i]; }
        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) Mt[i * 3 + j] = M[j * 3 + i];
        double T[9];
        build_T(Mt, T);
        if (g_conv & 8) {
            const double cx = 960, cy = 540, e = 1.0;
            double w0 = T[6] * cx + T[7] * cy + T[8];
            if (w0 < 0.15) {
                T[0] = 1; T[1] = 0; T[2] = 1e5;
                T[3] = 0; T[4] = 1; T[5] = 1e5;
                T[6] = 0; T[7] = 0; T[8] = 1;
            } else {
                double p0[2], px[2], py[2];
                #define MAP(x, y, o) do { double w_ = T[6] * (x) + T[7] * (y) + T[8]; o[0] = (T[0] * (x) + T[1] * (y) + T[2]) / w_; o[1] = (T[3] * (x) + T[4] * (y) + T[5]) / w_; } while (0)
                MAP(cx, cy, p0); MAP(cx + e, cy, px); MAP(cx, cy + e, py);
                double a = atan2(px[1] - p0[1], px[0] - p0[0]);
                if (g_conv & 16) a = 0; else if (g_conv & 32) a = -a;
                if (g_wide_cur) wide_bend(cx, cy, g_f / g_zoom, wide_dy > 0, &p0[0], &p0[1]);
                {   /* head position: where the gaze meets the screen, and how close it is */
                    struct xreal_pos_shm *ps = g_pos_shm; float pp[3] = {0}; uint32_t ep = 0, a1, a2; int pok = 0, pt = 0;
                    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
                    uint64_t nn = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec, pm = 0;
                    static uint64_t pn;
                    if (ps && g_dp_6dof && g_follow == 2) {
                        do { a1 = ps->seq; __sync_synchronize(); pok = ps->valid; ep = ps->epoch; pm = ps->mono_ns; for (int i = 0; i < 3; i++) pp[i] = ps->p[i]; __sync_synchronize(); a2 = ps->seq; } while ((a1 != a2 || (a1 & 1)) && ++pt < 4);
                        if (pt >= 4) { pok = g_pos_view.have; for (int i = 0; i < 3; i++) pp[i] = (float)(g_pos_view.ref[i] + g_pos_view.e[i]); ep = g_pos_view.epoch; pm = nn; }
                        if (nn > pm && nn - pm > 200000000ull) pok = 0;     /* sixd is gone */
                    }
                    if (glide_f > 0 && g_pos_view.have) {   /* the middle of the head's position comes along, softly too */
                        double k = glide_f < 0.05 ? glide_f : 0.05;
                        for (int i = 0; i < 3; i++) g_pos_view.ref[i] += (pp[i] - g_pos_view.ref[i]) * k;
                    }
                    pos_view_step(&g_pos_view, pp, pok, ep, pos_recenter, pn ? (double)(nn - pn) * 1e-9 : 0);
                    pn = nn;
                    g_pos_k = pos_parallax(g_pos_view.e, Rref, g_dist_m, 1.0 / g_zoom, g_f, cx, cy, &p0[0], &p0[1]);
                }
                double c = cos(a), sn = sin(a);
                double ltarget = g_dp_active_display ? g_loupe_target : 1.0;
                g_loupe_cur += (ltarget - g_loupe_cur) * 0.14;
                if (fabs(g_loupe_cur - ltarget) < 0.002) g_loupe_cur = ltarget;
                double eff_zoom = g_zoom * g_loupe_cur;
                if (eff_zoom < 0.25) eff_zoom = 0.25;
                if (eff_zoom > 4.0) eff_zoom = 4.0;
                double iz = g_pos_k / eff_zoom;
                double tx = p0[0] - iz * (c * cx - sn * cy);
                double ty = p0[1] - iz * (sn * cx + c * cy);
                /* 1-Euro adaptive filter on (tx, ty): eliminates micro-jitter / display shimmer
                 * when head is still (low cutoff ~1.5 Hz), while tracking fast head turns with ~0 lag. */
                static double fx = 0, fy = 0, vfx = 0, vfy = 0;
                static int have_f = 0;
                if (!have_f || fabs(tx - fx) > 400.0 || fabs(ty - fy) > 400.0) {
                    fx = tx; fy = ty; vfx = 0; vfy = 0; have_f = 1;
                } else {
                    const double dt_f = 1.0 / 120.0;
                    const double two_pi = 6.283185307179586;
                    /* Smooth derivative (cutoff = 10 Hz) */
                    double a_d = (two_pi * 10.0 * dt_f) / (1.0 + two_pi * 10.0 * dt_f);
                    vfx += a_d * ((tx - fx) / dt_f - vfx);
                    vfy += a_d * ((ty - fy) / dt_f - vfy);
                    double speed = sqrt(vfx * vfx + vfy * vfy); /* px/s */
                    double min_fc = (g_dp_profile == 5) ? 3.5 : 1.4; /* GAMING snappier, ANCHOR/WORK rock-solid */
                    double fc = min_fc + 0.04 * speed;
                    double a_x = (two_pi * fc * dt_f) / (1.0 + two_pi * fc * dt_f);
                    fx += a_x * (tx - fx);
                    fy += a_x * (ty - fy);
                }
                tx = fx;
                ty = fy;
                /* Subtle whole-pixel snap when practically motionless in WORK/READING/E-INK/CINEMA */
                static double snap_x = 0, snap_y = 0;
                static int have_snap = 0;
                if (g_dp_active_display && g_dp_profile >= 1 && g_dp_profile <= 4) {
                    double cone = (g_dp_profile == 4) ? 0.5 : 0.85;
                    if (!have_snap || fabs(tx - snap_x) > cone || fabs(ty - snap_y) > cone) {
                        snap_x = floor(tx + 0.5);
                        snap_y = floor(ty + 0.5);
                        have_snap = 1;
                    }
                    if (fabs(tx - snap_x) <= cone && fabs(ty - snap_y) <= cone) {
                        tx = snap_x;
                        ty = snap_y;
                    }
                } else {
                    have_snap = 0;
                }
                T[0] = iz * c; T[1] = -iz * sn; T[2] = tx + wide_dx;
                T[3] = iz * sn; T[4] = iz * c;  T[5] = ty + wide_dy;
                T[6] = 0; T[7] = 0; T[8] = 1;
                (void)py;
            }
        }
        compute_stereo_T(T, g_vsync_TT);
        g_vsync_TT_valid = 1;
    }
    if (g_vsync_TT_valid) warp_apply_eye(eye, g_vsync_TT[eye]);
}

#define DP_FACTORY_DUTY 26
#define DP_BOOST_DUTY 46
#define DP_BOOST_MIN_LUM 200

/* Dynamic HDR (films and DP games): a scene thread samples ~1300 luma points of the frame
 * on screen 4x a second (uncached reads, well under 1 ms) and asks for more OLED emission
 * duty only when the scene has highlights AND a low average light level. OLED power scales
 * with emitted light (APL x duty), so the extra duty is capped at the power of an
 * APL_REF frame at factory duty: bright scenes stay at the factory 26, dark scenes with
 * specular highlights / lamps / explosions get up to 46 -> highlights pop like HDR. */
#define HDR_APL_REF 0.10
#define HDR_ABL_START 0.20f
#define HDR_ABL_FULL 0.50f
#define HDR_ABL_MIN (20.0f / 26.0f)
/* 2026-12-14: 46 made saturated colours (a red logo, skin) look "super saturated": the boost
 * lifts every channel near full scale, and a saturated red is low luma, so it is never a
 * highlight but its red subpixel sits in the uncompensated top knot. Cap lower, rise slower,
 * and halve the boost at most on very colourful scenes (gentle: saturation stays). */
#define HDR_SETTLE_S 8.0   /* uptime; the old 60 s was a guess, phone boots failed on the CPU clock */
#define HDR_MAX_DUTY 40
#define HDR_RISE 0.10f
#define HDR_SAT_CUT 0.5f
static int64_t now_ms_dp(void);
static int64_t now_us_dp(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000; }
static volatile int g_hdr_want = 0;          /* main loop: HDR on + content that may use it */
static volatile int g_hdr_scene_duty = 0;    /* scene thread result, 0 = none yet */
static void *(*g_sys_mmap)(uint64_t, uint32_t);
static int (*g_sys_munmap)(void *, uint32_t);

/* The scene thread reads DP/app frames through MMZ mappings; those buffers (VB
 * pool 6, launcher menu frames) can be destroyed while a mapping is cached, and a
 * read from a dead mapping is an instant SIGSEGV (dpgdc died 111 s after boot
 * when the launcher paused DP for the menu and pool 6 was released mid-read).
 * Keep all mappings behind a mutex and drop the whole cache whenever a buffer
 * owner is torn down. Caller holds g_hdr_map_lock. */
static pthread_mutex_t g_hdr_map_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uint32_t pa, size; void *va; } g_hdr_maps[16];
static int g_hdr_map_next;

static void *hdr_map_y_locked(uint32_t pa, uint32_t size) {
    for (int i = 0; i < 16; i++)
        if (g_hdr_maps[i].va && g_hdr_maps[i].pa == pa && g_hdr_maps[i].size >= size)
            return g_hdr_maps[i].va;
    if (!g_sys_mmap) return NULL;
    int i = g_hdr_map_next++ & 15;
    if (g_hdr_maps[i].va && g_sys_munmap) g_sys_munmap(g_hdr_maps[i].va, g_hdr_maps[i].size);
    g_hdr_maps[i].va = g_sys_mmap(pa, size);
    if (g_hdr_maps[i].va == MAP_FAILED) g_hdr_maps[i].va = NULL;
    g_hdr_maps[i].pa = pa; g_hdr_maps[i].size = size;
    return g_hdr_maps[i].va;
}

static void hdr_maps_clear(void) {
    pthread_mutex_lock(&g_hdr_map_lock);
    for (int i = 0; i < 16; i++) {
        if (g_hdr_maps[i].va && g_sys_munmap) g_sys_munmap(g_hdr_maps[i].va, g_hdr_maps[i].size);
        g_hdr_maps[i].va = NULL; g_hdr_maps[i].pa = 0; g_hdr_maps[i].size = 0;
    }
    g_hdr_map_next = 0;
    pthread_mutex_unlock(&g_hdr_map_lock);
}

static volatile int g_pixel_shift;  /* pixel_shift=1: move the OLED scan window against burn-in */
static volatile unsigned g_shift_req;   /* counts the shifts asked for by dp_still_feed */
static volatile int g_dp_active_display;

static void *hdr_scene_thread(void *arg) {
    (void)arg;
    float lin[256];
    for (int i = 0; i < 256; i++) { float v = (i - 16) / 219.0f; if (v < 0) v = 0; if (v > 1) v = 1; lin[i] = powf(v, 2.2f); }
    float gain = 1.0f, last_apl = 0;
    int64_t log_ms = 0;
    for (;;) {
        int hdr = g_hdr_want;
        if (!hdr) { gain = 1.0f; g_hdr_scene_duty = 0; }
        if (!g_have_frame || (!hdr && !(g_pixel_shift && g_dp_active_display))) { usleep(500000); continue; }
        usleep(hdr ? 250000 : 1000000);   /* without HDR only the still-picture check needs it */
        static struct dp_still still;
        static uint8_t grid[STILL_N];
        enum { GX = 64, GY = 36 };
        int hist[64] = {0}, nbright = 0, nsat = 0;
        double sum = 0;
        int64_t t0 = now_us_dp();
        /* Snapshot the frame under the mapping lock: a concurrent DP pause frees
         * pool 6 and invalidates every mapping, and g_cur/g_dims must not tear. */
        pthread_mutex_lock(&g_hdr_map_lock);
        uint32_t seq0 = g_fseq;
        __sync_synchronize();
        uint32_t pa = g_cur[0], w = g_dims[0], h = g_dims[1], sy = g_dims[2];
        uint32_t sc = g_dims[3], pu = g_cur[1], pv = g_cur[2];
        int fmt = g_fmt;
        __sync_synchronize();
        if ((seq0 & 1) || g_fseq != seq0) { pthread_mutex_unlock(&g_hdr_map_lock); continue; }
        if (!pa || w < 64 || h < 36 || sy < w || sy > 8192 || h > 4096) {
            pthread_mutex_unlock(&g_hdr_map_lock);
            continue;
        }
        const volatile uint8_t *y = hdr_map_y_locked(pa, sy * h);
        if (!y) {
            pthread_mutex_unlock(&g_hdr_map_lock);
            g_hdr_scene_duty = DP_FACTORY_DUTY;
            continue;
        }
        /* chroma planes (planar YUV420 only): count bright saturated samples */
        const volatile uint8_t *cu = NULL, *cv = NULL;
        if (fmt == 2 && pu && pv && sc >= w / 2 && sc <= 4096) {
            cu = hdr_map_y_locked(pu, sc * (h / 2));
            cv = cu ? hdr_map_y_locked(pv, sc * (h / 2)) : NULL;
            if (!cv) cu = NULL;
        }
        for (int gy = 0; gy < GY; gy++) {
            int yy = (h * (2 * gy + 1)) / (2 * GY);
            const volatile uint8_t *row = y + (size_t)yy * sy;
            for (int gx = 0; gx < GX; gx++) {
                int xx = (w * (2 * gx + 1)) / (2 * GX);
                uint8_t v = row[xx];
                grid[gy * GX + gx] = v;
                sum += lin[v];
                hist[v >> 2]++;
                if (v >= 191) nbright++;   /* >= 80 % of the video range: a highlight */
                if (cu) {
                    size_t ci = (size_t)(yy / 2) * sc + xx / 2;
                    int du = cu[ci] - 128, dv = cv[ci] - 128;
                    /* BT.709: the strongest channel of this sample */
                    int r = v + (1575 * dv) / 1000, g = v - (187 * du + 468 * dv) / 1000, bl = v + (1856 * du) / 1000;
                    int mx = r > g ? (r > bl ? r : bl) : (g > bl ? g : bl);
                    if (mx >= 170 && du * du + dv * dv >= 40 * 40) nsat++;
                }
            }
        }
        pthread_mutex_unlock(&g_hdr_map_lock);
        if (g_pixel_shift && dp_still_feed(&still, grid, now_ms_dp())) g_shift_req++;
        if (!hdr) continue;
        float satf = (float)nsat / (GX * GY);
        float apl = (float)(sum / (GX * GY));
        int top = GX * GY / 100, acc = 0, b = 63;   /* 99th percentile */
        for (; b > 0; b--) { acc += hist[b]; if (acc > top) break; }
        float p99 = ((b * 4 + 2) - 16) / 219.0f;
        /* Highlights are small by nature (lamps, reflections, sparks: well under 1 % of the
         * frame, smaller still on the virtual screen), so count bright samples instead of a
         * percentile: 3 samples (~0.13 % of the frame) start the boost, 10 give it all. */
        float hl = (nbright - 2) / 8.0f;
        if (hl < 0) hl = 0; if (hl > 1) hl = 1;
        hl = hl * hl * (3 - 2 * hl);
        float gmax = (float)HDR_MAX_DUTY / DP_FACTORY_DUTY;
        float budget = (float)(HDR_APL_REF / (apl > 0.005f ? apl : 0.005f));
        if (budget < 1) budget = 1; if (budget > gmax) budget = gmax;
        float target = 1 + (budget - 1) * hl;
        /* saturated colour on 2..15 % of the frame takes up to HDR_SAT_CUT of the boost */
        float sk = (satf - 0.02f) / 0.13f;
        if (sk < 0) sk = 0; if (sk > 1) sk = 1;
        sk = sk * sk * (3 - 2 * sk);
        target = 1 + (target - 1) * (1 - HDR_SAT_CUT * sk);
        /* Battery first: bright scenes are where an OLED burns its power. Above APL 0.20 lower
         * the duty like a TV's ABL (eyes adapt to a bright scene): 26 -> 20 at APL >= 0.50. */
        if (apl > HDR_ABL_START) {
            float k = (apl - HDR_ABL_START) / (HDR_ABL_FULL - HDR_ABL_START);
            if (k > 1) k = 1;
            float abl = 1 - (1 - HDR_ABL_MIN) * k;
            if (abl < target) target = abl;
        }
        if (apl > 2 * last_apl + 0.02f && target < gain) gain = target;   /* cut to a bright scene: drop now */
        else gain += (target - gain) * (target > gain ? HDR_RISE : 0.5f);
        last_apl = apl;
        int duty = (int)(DP_FACTORY_DUTY * gain + 0.5f);
        if (duty > HDR_MAX_DUTY) duty = HDR_MAX_DUTY;
        if (duty < 20) duty = 20;
        g_hdr_scene_duty = duty;
        int64_t ms = now_ms_dp();
        static int logged_duty = -1;
        if (ms - log_ms >= 10000 || (duty != logged_duty && ms - log_ms >= 1000)) {
            log_ms = ms;
            logged_duty = duty;
            printf("hdr: apl %.3f p99 %.2f bright %d hl %.2f sat %.3f%s -> duty %d (%lld us)\n", apl, p99, nbright, hl,
                   satf, cu ? "" : "(n/a)", duty,
                   (long long)(now_us_dp() - t0));
        }
    }
    return NULL;
}
static int64_t now_ms_dp(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void *ct_baseline_log_thread(void *lib) {
    sleep(8);
    int (*b)(uint8_t, uint16_t, int8_t, int8_t, int *, int *) = dlsym(lib, "NRDisplayGetColorTemperatureBaseline");
    int (*g)(uint8_t, int *, int *) = dlsym(lib, "NRDisplayGetColorTemperature");
    {
        int (*dmin)(int *) = dlsym(lib, "NRDisplayGetDutyMinValue");
        int (*dmax)(int *) = dlsym(lib, "NRDisplayGetDutyMaxValue");
        int (*dval)(int *) = dlsym(lib, "NRDisplayGetDutyValue");
        int (*lmin)(int *) = dlsym(lib, "NRDisplayGetLuminanceMinValue");
        int (*lmax)(int *) = dlsym(lib, "NRDisplayGetLuminanceMaxValue");
        int (*lval)(int *) = dlsym(lib, "NRDisplayGetLuminanceValue");
        int a = -1, c = -1, d = -1, e = -1, f = -1, h = -1;
        if (dmin) dmin(&a); if (dmax) dmax(&c); if (dval) dval(&d);
        if (lmin) lmin(&e); if (lmax) lmax(&f); if (lval) lval(&h);
        printf("ct: duty min=%d max=%d cur=%d | lum min=%d max=%d cur=%d\n", a, c, d, e, f, h);
    }
    if (!b) return NULL;
    static const int lums[] = {80, 140, 230, 500};
    for (int e = 0; e < 2; e++) {
        int x = 0, y = 0;
        if (g) { int r = g((uint8_t)e, &x, &y); printf("ct: eye%d current rc=%d (%d,%d)\n", e, r, x, y); }
        for (int i = 0; i < 4; i++) {
            x = y = 0; int r0 = b((uint8_t)e, (uint16_t)lums[i], 0, 0, &x, &y);
            int x2 = 0, y2 = 0; int r1 = b((uint8_t)e, (uint16_t)lums[i], 19, 17, &x2, &y2);
            printf("ct: eye%d lum%d base rc=%d (%d,%d) | off(19,17) rc=%d (%d,%d)\n", e, lums[i], r0, x, y, r1, x2, y2);
        }
    }
    fflush(stdout);
    return NULL;
}

/* sixd lifecycle. It holds the gray camera: SIGTERM only, a killed client stays in
 * media_service until reboot. */
static pid_t g_sixd = 0;
static void sixd_tick(int want) {
    static double next_t, term_t; static int fails;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); double t = ts.tv_sec + ts.tv_nsec * 1e-9;
    if (g_sixd > 0) {
        int st;
        if (waitpid(g_sixd, &st, WNOHANG) == g_sixd) {
            int rc = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
            printf("6dof: sixd ended (%d)\n", rc);
            g_sixd = 0; term_t = 0;
            fails = rc ? fails + 1 : 0;
            next_t = t + (rc == 5 ? 2 : fails > 3 ? 120 : 10);
        } else if (!want && t - term_t > 5) { kill(g_sixd, SIGTERM); term_t = t; }
        return;
    }
    if (!want) { fails = 0; next_t = 0; return; }
    if (t < next_t || t < 60) return;                       /* CLOCK_MONOTONIC = uptime: not during boot */
    if (access("/dev/shm/xreal_imu", F_OK) != 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        int fd = open("/tmp/sixd.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
        for (int i = 3; i < 256; i++) close(i);
        execl("/usrdata/opt/phost/sixd", "sixd", "0", "d", (char *)NULL);
        _exit(127);
    }
    if (pid > 0) { g_sixd = pid; printf("6dof: sixd started pid %d\n", (int)pid); }
}
static volatile int g_dp_sharp;     /* dp_sharp=0..4, see dp_sharp.h */

static void *pose_thread(void *arg) {
    (void)arg;
    struct xreal_pose_shm *sh = NULL;
    for (;;) {
        usleep(40000); /* 25 Hz housekeeping: config, phost lifecycle, recenter flag, watchdog */
        if (!g_3dof) continue;
        if (g_phost > 0 && waitpid(g_phost, NULL, WNOHANG) == g_phost) { printf("3dof: phost died\n"); g_phost = 0; }
        sixd_tick(g_dp_6dof && g_follow == 2 && !g_mini_cur && !g_vr_cast && g_phost > 0 && !g_phost_taponly && g_dp_active_display);
        if (g_dp_6dof && !g_pos_shm) {
            int pfd = open("/dev/shm/xreal_pos", O_RDONLY);
            if (pfd >= 0) { void *pmap = mmap(0, 4096, PROT_READ, MAP_SHARED, pfd, 0); close(pfd); if (pmap != MAP_FAILED) g_pos_shm = pmap; }
        }
        { /* follow speed from the launcher config, re-read every ~0.5 s */
            static unsigned tick; static time_t mt; static ino_t mino;
            if ((tick++ % 12) == 0) {
                struct stat st;
                {   /* flags that must not outlive a reboot: "0".."3" in /tmp */
                    int v[2] = {0, 0};
                    for (int k = 0; k < 2; k++) {
                        FILE *ff = fopen(k ? "/tmp/dp_mini" : "/tmp/dp_wide", "r");
                        if (ff) { if (fscanf(ff, "%d", &v[k]) != 1 || v[k] < 0 || v[k] > 3 - k) v[k] = 0; fclose(ff); }
                    }
                    if (v[0] != g_dp_wide) { g_dp_wide = v[0]; mt = 0; printf("dp: wide %d\n", v[0]); }
                    if (v[1] != g_dp_mini) { g_dp_mini = v[1]; printf("dp: mini %d\n", v[1]); }
                }
                /* the launcher rewrites the file via rename: a new inode even within the same second */
                if (!stat("/usrdata/xreal_launcher.conf", &st) && (st.st_mtime != mt || st.st_ino != mino)) {
                    mt = st.st_mtime; mino = st.st_ino;
                    FILE *cf = fopen("/usrdata/xreal_launcher.conf", "r");
                    if (cf) {
                        char l[128]; int mode = 1, prof = 0, hdr = 0, tone = 0; double tau = 1.2, dist = 400;
                        int s3d = 0, s3swap = 0, s3m = 0, s3depth = 0, sharp = 0, shift = 0, six = 0, night = 0, lying = 1, acen = 1;
                        int dep3d = 0, depmodel = 0, depinv = 0;
                        int ctl[DC_COUNT];
                        for (int k=0;k<DC_COUNT;k++) ctl[k]=depth_ctl[k].def;
                        while (fgets(l, sizeof l, cf)) {
                            if (!strncmp(l, "dp_3d=", 6)) s3d = atoi(l + 6);
                            else if (!strncmp(l, "dp_3d_swap=", 11)) s3swap = atoi(l + 11);
                            else if (!strncmp(l, "dp_3d_method=", 13)) s3m = atoi(l + 13);
                            else if (!strncmp(l, "dp_3d_depth=", 12)) s3depth = atoi(l + 12);
                            else if (!strncmp(l, "depth3d=", 8)) dep3d = atoi(l + 8);
                            else if (!strncmp(l, "depth3d_model=", 14)) depmodel = atoi(l + 14);
                            else if (!strncmp(l, "depth3d_", 8)) {
                                for (int k=0;k<DC_COUNT;k++) {
                                    size_t n = strlen(depth_ctl[k].key);
                                    if (!strncmp(l, depth_ctl[k].key, n) && l[n]=='=')
                                        ctl[k] = depth_bound(k, atoi(l+n+1));
                                }
                            }
                            else if (!strncmp(l, "follow_mode=", 12)) mode = atoi(l + 12);
                            else if (!strncmp(l, "follow_tau=", 11)) tau = atof(l + 11);
                            else if (!strncmp(l, "dp_distance_cm=", 15)) dist = atof(l + 15);
                            else if (!strncmp(l, "dp_profile=", 11)) prof = atoi(l + 11);
                            else if (!strncmp(l, "dp_hdr=", 7)) hdr = atoi(l + 7);
                            else if (!strncmp(l, "color_tone=", 11)) tone = atoi(l + 11);
                            else if (!strncmp(l, "dp_sharp=", 9)) sharp = atoi(l + 9);
                            else if (!strncmp(l, "pixel_shift=", 12)) shift = atoi(l + 12);
                            else if (!strncmp(l, "dp_6dof=", 8)) six = atoi(l + 8);
                            else if (!strncmp(l, "night_filter=", 13)) night = atoi(l + 13);
                            else if (!strncmp(l, "lying_mode=", 11)) lying = atoi(l + 11);
                            else if (!strncmp(l, "auto_center=", 12)) acen = atoi(l + 12);
                        }
                        g_dp_sharp = sharp > 0 && sharp < DP_SHARP_LEVELS ? sharp : 0;
                        g_pixel_shift = shift == 1;
                        g_lying_mode = lying != 0;
                        if (acen < 0 || acen > 2) acen = 1;
                        if (acen != g_auto_center) { g_auto_center = acen; printf("3dof: auto center %d\n", acen); }
                        if ((six == 1) != g_dp_6dof) printf("6dof: %s\n", six == 1 ? "on" : "off");
                        g_dp_6dof = six == 1;
                        if (s3d < 0 || s3d > 2) s3d = 0;
                        if (s3d != g_dp_3d || (s3swap != 0) != g_dp_3d_swap || (s3m == 1) != g_dp_3d_method)
                            printf("dp: 3d=%s swap=%d method=%s\n", s3d == 1 ? "SBS" : s3d == 2 ? "TB" : "off",
                                   s3swap != 0, s3m == 1 ? "table" : "address");
                        g_dp_3d_swap = s3swap != 0;
                        g_dp_3d_method = s3m == 1;
                        g_dp_3d = s3d;
                        if (s3depth < -80) s3depth = -80;
                        if (s3depth > 80) s3depth = 80;
                        if (s3depth != g_dp_3d_depth) printf("dp: 3d depth %+d px\n", s3depth);
                        g_dp_3d_depth = s3depth;
                        if (dep3d < 0 || dep3d > 4) dep3d = 0;
                        depinv = ctl[DC_INVERT];
                        for (int k=0;k<DC_COUNT;k++) {
                            if (controls[k] != ctl[k]) printf("depth3d: %s=%d\n", depth_ctl[k].key, ctl[k]);
                            controls[k] = ctl[k];
                        }
                        if (dep3d != g_depth3d || depmodel != g_depth_model || depinv != g_depth_invert)
                            printf("depth3d: mode=%d model=%s invert=%d\n", dep3d, depmodel ? "OLD" : "NEW", depinv);
                        g_depth3d = dep3d; g_depth_model = depmodel; g_depth_invert = depinv;
                        if (prof < 0 || prof > 5) prof = 0;
                        hdr = hdr ? 1 : 0;
                        if (tone < 0 || tone > 2) tone = 0;
                        if (night < 0 || night >= NIGHT_LEVELS) night = 0;
                        if (night != g_night) { g_night = night; g_dp_profile_dirty = 1; printf("dp: night filter %d\n", night); }
                        if (prof != g_dp_profile || hdr != g_dp_hdr || tone != g_color_tone) {
                            g_dp_profile = prof;
                            g_dp_hdr = hdr;
                            g_color_tone = tone;
                            g_dp_profile_dirty = 1;
                            printf("dp: profile=%d hdr=%d\n", prof, hdr);
                        }
                        if (dist < 100) dist = 100; if (dist > 1000) dist = 1000;
                        g_dist_m = dist / 100.0;
                        g_zoom = 4.0 / g_dist_m; if (g_zoom > 2.0) g_zoom = 2.0;
                        printf("3dof: distance %.2f m -> zoom %.2f\n", g_dist_m, g_zoom);
                        fclose(cf);
                        if (tau < 0.05) tau = 0.05; if (tau > 10) tau = 10;
                        g_tau = tau;
                        int new_follow = (mode == 2 || g_dp_wide) ? 2 : (mode ? 1 : 0);   /* the ends of a wide screen are reached by turning the head */
                        if (new_follow == 2 && g_follow != 2) g_pose_recenter_req = 1;
                        g_follow = new_follow;
                        g_static_dirty = 1;
                        printf("3dof: follow_mode %d (%s) tau %.2f s\n", g_follow,
                               g_follow == 2 ? "anchor" : g_follow == 1 ? "follow" : "off", tau);
                    }
                }
            }
        }
        if (!g_follow && !g_vr_cast) {
            if (g_phost > 0 || sh) {
                g_pose_shm = NULL;
                usleep(20000);
                phost_stop();
                if (sh) { munmap((void *)sh, 4096); sh = NULL; }
                g_pose_recenter_req = 1;
            }
            continue;
        }
        {   /* menu only on screen -> taps-only phost (see g_phost_taponly) */
            static int menu_pid = -1, menu_is_launcher = 0;
            int ap = g_app ? g_app_pid : 0;
            if (ap != menu_pid) {
                menu_pid = ap; menu_is_launcher = 0;
                if (ap > 0) {
                    char cp[48], cm[32] = {0};
                    snprintf(cp, sizeof cp, "/proc/%d/comm", ap);
                    FILE *cf = fopen(cp, "r");
                    if (cf) { if (fgets(cm, sizeof cm, cf)) menu_is_launcher = !strncmp(cm, "xreal_launcher", 14); fclose(cf); }
                }
            }
            /* Boot exactly as before: no IMU restart in the first 60 s of uptime (the
             * vendor IMU driver wedges when reconfigured during boot, see sensors-follow.sh
             * BOOT_GRACE, and a phone host may drop the USB link under extra boot load). */
            static int boot_grace = 1;
            if (boot_grace) {
                double up = 0;
                FILE *uf = fopen("/proc/uptime", "r");
                if (uf) { if (fscanf(uf, "%lf", &up) != 1) up = 0; fclose(uf); }
                if (up >= 60.0) boot_grace = 0;
            }
            int taponly = !boot_grace && menu_is_launcher && g_follow == 1 && !g_vr_cast &&
                          access("/usrdata/opt/var/pose-menu-full", F_OK) != 0;
            if (g_phost > 0 && g_phost_taponly != taponly) {
                g_pose_shm = NULL;
                usleep(20000);
                phost_stop();
                if (sh) { munmap((void *)sh, 4096); sh = NULL; }
            }
            if (taponly != g_pose_taponly) { g_pose_taponly = taponly; g_static_dirty = 1; }
            if (g_phost <= 0 && !getenv("NOPHOST")) {
                if (sh) { g_pose_shm = NULL; usleep(20000); munmap((void *)sh, 4096); sh = NULL; }
                g_pose_recenter_req = 1;
                phost_start(taponly);
                usleep(300000);
            }
            if (taponly) continue;
        }
        if (!sh) {
            int fd = open("/dev/shm/xreal_pose", O_RDONLY);
            if (fd < 0) { usleep(150000); continue; }
            sh = mmap(0, 4096, PROT_READ, MAP_SHARED, fd, 0); close(fd);
            if (sh == MAP_FAILED) { sh = NULL; continue; }
            g_pose_shm = sh;
            printf("3dof: pose shm attached (vsync-locked 120 Hz)\n");
        }
        if (!g_vis_drift_shm) {
            int vfd = open(XREAL_VIS_DRIFT_SHM, O_RDONLY);
            if (vfd >= 0) {
                void *vm = mmap(0, 4096, PROT_READ, MAP_SHARED, vfd, 0);
                close(vfd);
                if (vm != MAP_FAILED) g_vis_drift_shm = (struct xreal_vis_drift_shm *)vm;
            }
        }
        g_anchor_lock = (access("/tmp/anchor_lock", F_OK) == 0) ? 1 : 0;
        if (access("/tmp/pose_recenter", F_OK) == 0) {
            unlink("/tmp/pose_recenter");
            g_pose_recenter_req = 1;
            g_recenter_count++;
            printf("3dof: recentered\n");
        }
        {   /* Live virtual loupe zoom (1.0..2.5) via /tmp/dp_zoom (tmpfs, <40 ms response) */
            static time_t zmt;
            struct stat zst;
            if (!stat("/tmp/dp_zoom", &zst) && zst.st_mtime != zmt) {
                zmt = zst.st_mtime;
                FILE *zf = fopen("/tmp/dp_zoom", "r");
                if (zf) {
                    double v = 1.0;
                    if (fscanf(zf, "%lf", &v) == 1) {
                        if (v < 1.0) v = 1.0;
                        if (v > 2.5) v = 2.5;
                        g_loupe_target = v;
                        printf("dp: loupe zoom %.2fx\n", v);
                    }
                    fclose(zf);
                }
            }
        }
        {   /* Optional live tuning of pose prediction latency (ms) via /tmp/gdc_pred */
            static time_t pmt;
            struct stat pst;
            if (!stat("/tmp/gdc_pred", &pst) && pst.st_mtime != pmt) {
                pmt = pst.st_mtime;
                FILE *pf = fopen("/tmp/gdc_pred", "r");
                if (pf) {
                    double v = g_pred_ms;
                    if (fscanf(pf, "%lf", &v) == 1 && v >= 0.0 && v <= 40.0) {
                        g_pred_ms = v;
                        printf("3dof: prediction %.1f ms\n", g_pred_ms);
                    }
                    fclose(pf);
                }
            }
        }
        {   /* Optional live tuning of warp update phase (0=frame cb, 1..8=vo1 ev2 #k) via /tmp/gdc_phase */
            static time_t phmt;
            struct stat phst;
            if (!stat("/tmp/gdc_phase", &phst) && phst.st_mtime != phmt) {
                phmt = phst.st_mtime;
                FILE *pf = fopen("/tmp/gdc_phase", "r");
                if (pf) {
                    int v = g_warp_phase;
                    if (fscanf(pf, "%d", &v) == 1 && v >= 0 && v <= 8) {
                        g_warp_phase = v;
                        printf("3dof: warp phase %d\n", g_warp_phase);
                    }
                    fclose(pf);
                }
            }
        }
        {   /* IMU watchdog: another libimu user calling NRImuStop() silences phost */
            static uint64_t lastp; static double lastp_t;
            struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
            double tnow = ts.tv_sec + ts.tv_nsec * 1e-9;
            if (sh->packets != lastp) { lastp = sh->packets; lastp_t = tnow; }
            else if (lastp_t > 0 && tnow - lastp_t > 1.5 && g_phost > 0) {
                printf("3dof: no IMU packets for %.1f s -> restarting phost\n", tnow - lastp_t);
                g_pose_shm = NULL;
                usleep(20000);
                phost_stop();
                munmap((void *)sh, 4096); sh = NULL; g_pose_recenter_req = 1; lastp = 0; lastp_t = 0;
                continue;
            }
        }
    }
    return NULL;
}
/* Pose to the host over UDP 8768. A client sends "XRP1SUB" (at least every 3 s); dpgdc
 * then streams every new phost pose to it, at most one packet per 2 ms:
 *   "XRP1", u32 seq, u64 pose CLOCK_MONOTONIC ns, f32 q[4] (x y z w, Pilot head frame:
 *   X right, Y up, Z back), u64 send CLOCK_MONOTONIC ns, u32 recenter count, f32 horizontal
 *   field of view of the DP frame as shown, degrees (48 bytes, little endian). The client
 *   must render with exactly that angle, or the world swims with the head. Rotation only: the client takes the pose at a new recenter count (the
 *   glasses' usual recenter gesture) as its new "straight ahead". */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
struct __attribute__((packed)) posecast_pkt { char magic[4]; uint32_t seq; uint64_t t_ns; float q[4]; uint64_t send_ns; uint32_t recenter; float hfov; };
static uint64_t now_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void *posecast_thread(void *arg) {
    (void)arg;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET; a.sin_port = htons(8768); a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) < 0) { printf("vr: posecast bind failed\n"); return NULL; }
    struct sockaddr_in cli = {0};
    uint64_t last_sub = 0, last_send = 0;
    uint32_t last_seq = 0, out_seq = 0;
    for (;;) {
        struct pollfd pf = {fd, POLLIN, 0};
        if (poll(&pf, 1, g_vr_cast ? 1 : 500) > 0) {
            char b[16]; struct sockaddr_in from; socklen_t fl = sizeof from;
            ssize_t n = recvfrom(fd, b, sizeof b, 0, (struct sockaddr *)&from, &fl);
            if (n >= 7 && !memcmp(b, "XRP1SUB", 7)) {
                if (!g_vr_cast || cli.sin_addr.s_addr != from.sin_addr.s_addr || cli.sin_port != from.sin_port)
                    printf("vr: head tracking client %s:%d\n", inet_ntoa(from.sin_addr), ntohs(from.sin_port));
                cli = from; last_sub = now_ns();
                if (!g_vr_cast) { g_vr_cast = 1; g_static_dirty = 1; }
            }
        }
        uint64_t t = now_ns();
        if (g_vr_cast && t - last_sub > 3000000000ull) {
            g_vr_cast = 0; g_static_dirty = 1; g_pose_recenter_req = 1;
            printf("vr: head tracking client gone\n");
        }
        struct xreal_pose_shm *sh = g_pose_shm;
        if (!g_vr_cast || !sh || t - last_send < 2000000ull) continue;
        struct posecast_pkt p; uint32_t s1, s2; int tries = 0;
        do {
            s1 = sh->seq; __sync_synchronize();
            for (int i = 0; i < 4; i++) p.q[i] = sh->q[i];
            p.t_ns = sh->mono_ns;
            __sync_synchronize(); s2 = sh->seq;
        } while ((s1 != s2 || (s1 & 1)) && ++tries < 8);
        if (tries >= 8 || !sh->valid || s1 == last_seq) continue;
        last_seq = s1;
        if (getenv("POSECAST_VISDRIFT")) {   /* off by default: the correction turns about
             * phost's world Y, which is not vertical, so it slowly tilted the VR view.
             * Same camera-confirmed gyro yaw bias as the DP picture (xreal_als): integrated
             * continuously, never reset, so the VR view does not slowly turn during a long
             * film and the correction itself never jumps (a few hundredths of a degree per
             * packet at most). */
            static double corr = 0.0;
            static uint64_t prev_t = 0;
            struct xreal_vis_drift_shm *vd = g_vis_drift_shm;
            double rate = 0.0;
            if (vd && vd->magic == XREAL_VIS_DRIFT_MAGIC) {
                uint32_t v1, v2, valid = 0; uint64_t acc = 0; int vt = 0;
                do {
                    v1 = vd->seq; __sync_synchronize();
                    valid = vd->valid; rate = vd->yaw_bias_rate; acc = vd->accept_mono_ns;
                    __sync_synchronize(); v2 = vd->seq;
                } while ((v1 != v2 || (v1 & 1)) && ++vt < 4);
                if (vt >= 4 || !valid || fabs(rate) > 0.005 || !acc || t < acc ||
                    (double)(t - acc) * 1e-9 > VIS_STALE_S)
                    rate = 0.0;
            }
            if (prev_t && p.t_ns > prev_t && p.t_ns - prev_t < 50000000ull)
                corr = remainder(corr + rate * (double)(p.t_ns - prev_t) * 1e-9, 2.0 * M_PI);
            prev_t = p.t_ns;
            if (fabs(corr) > 1e-7) { /* same rotation as vsync_pose_update: q' = yaw(-corr) * q */
                double sy = sin(-0.5 * corr), cy = cos(-0.5 * corr);
                double q0 = p.q[0], q1 = p.q[1], q2 = p.q[2], q3 = p.q[3];
                p.q[0] = cy * q0 + sy * q2; p.q[1] = cy * q1 + sy * q3;
                p.q[2] = cy * q2 - sy * q0; p.q[3] = cy * q3 - sy * q1;
            }
        }
        memcpy(p.magic, "XRP1", 4); p.seq = ++out_seq; p.send_ns = now_ns(); p.recenter = g_recenter_count;
        /* source px s shows at display px s * zoom; display px d is at atan(d / f) */
        p.hfov = (float)(2.0 * atan(960.0 * g_zoom / g_f) * 180.0 / M_PI);
        sendto(fd, &p, sizeof p, MSG_DONTWAIT, (struct sockaddr *)&cli, sizeof cli);
        last_send = t;
    }
    return NULL;
}
static void *warp_thread(void *arg) {
    (void)arg; char last[128] = "";
    for (;;) {
        usleep(50000);
        FILE *f = fopen("/tmp/gdc_w", "r"); char line[128] = "";
        if (!f) continue;
        if (!fgets(line, sizeof line, f)) line[0] = 0;
        fclose(f);
        if (!strcmp(line, last)) continue;
        strcpy(last, line);
        double dx = 0, dy = 0, z = 1, fl = g_f, sg[3] = {g_sgn[0], g_sgn[1], g_sgn[2]};
        int cv = g_conv; double tau = g_tau, ds = g_disp_sign;
        sscanf(line, "%lf %lf %lf %lf %lf %lf %lf %d %lf %lf", &dx, &dy, &z, &fl, &sg[0], &sg[1], &sg[2], &cv, &tau, &ds);
        g_conv = cv; g_tau = tau; g_disp_sign = ds;
        g_ctl_dx = dx; g_ctl_dy = dy; g_zoom = z > 0.1 ? z : 1; g_f = fl; memcpy(g_sgn, sg, sizeof sg);
        if (!g_3dof) { double T[9], TT[2][9]; build_T(NULL, T); memcpy(TT[0], T, sizeof T); memcpy(TT[1], T, sizeof T); warp_apply(TT); }
        printf("warp: shift %g %g zoom %g f %g sign %g %g %g\n", dx, dy, g_zoom, g_f, g_sgn[0], g_sgn[1], g_sgn[2]);
    }
    return NULL;
}
/* Both eyes show the SAME source frame. Each eye's GDC is fed from its own VO callback; a DP
 * frame published between the two callbacks of one refresh used to reach one eye a refresh
 * (8.3 ms) before the other: harmless in 2D, but in 3D moving objects then get a false
 * disparity (depth shimmer on motion). The first callback of a refresh takes a consistent
 * snapshot (seqlock) and the other eye reuses it if it comes within EYESYNC_US. */
struct fsnap { uint32_t pa[3], d[5], fmt, seq; };
static _Atomic unsigned eye_frames[2], eye_skips[2];
static uint32_t eye_seq[2];
static struct fsnap g_snap;
static int64_t g_snap_us;
static int g_snap_eye = -1;
static volatile int g_snap_lock;
static int64_t g_eyesync_us = 4000;   /* half a 120 Hz refresh; env EYESYNC_US, 0 = off */
static int64_t g_eye_last_us[2];
/* stats for the 5 s line: offset eye0 -> eye1 callback, shared / own snapshots */
static volatile int64_t g_eoff_min = 1 << 30, g_eoff_max, g_eoff_sum;
static volatile int g_eoff_n, g_sync_shared, g_sync_own;
static void frame_read(struct fsnap *s) {
    for (int i = 0; i < 100; i++) {
        uint32_t q = g_fseq;
        if (q & 1) continue;
        __sync_synchronize();
        for (int k = 0; k < 3; k++) s->pa[k] = g_cur[k];
        for (int k = 0; k < 5; k++) s->d[k] = g_dims[k];
        s->fmt = g_fmt;
        __sync_synchronize();
        if (g_fseq == q) { s->seq = q; return; }
    }
}
static void frame_for_eye(int eye, struct fsnap *out) {
    int64_t now = now_us_dp();
    while (__sync_lock_test_and_set(&g_snap_lock, 1)) { }
    int other = 1 - eye;
    if (g_eye_last_us[other]) {
        int64_t dt = now - g_eye_last_us[other];
        if (eye == 1 && dt >= 0 && dt < 8400) {
            if (dt < g_eoff_min) g_eoff_min = dt;
            if (dt > g_eoff_max) g_eoff_max = dt;
            g_eoff_sum += dt; g_eoff_n++;
        }
    }
    g_eye_last_us[eye] = now;
    if (g_eyesync_us > 0 && g_snap_eye == other && now - g_snap_us < g_eyesync_us) {
        *out = g_snap;          /* second eye of this refresh: same frame as the first */
        g_snap_eye = -1;
        g_sync_shared++;
    } else {
        frame_read(&g_snap);
        g_snap_us = now;
        g_snap_eye = eye;
        *out = g_snap;
        g_sync_own++;
    }
    if (eye_seq[eye] != out->seq) {
        uint32_t delta = out->seq - eye_seq[eye];
        if (eye_seq[eye] && delta > 2 && delta < 10000) eye_skips[eye] += delta / 2 - 1;
        eye_seq[eye] = out->seq;
        eye_frames[eye]++;
    }
    __sync_lock_release(&g_snap_lock);
}

static int vo_cb(int is_vo0, int event, void *info, int size) {
    (void)info; (void)size;
    int vo = is_vo0 ? 0 : 1;
    if (event >= 0 && event < 8) cb_count[vo][event]++;
    if (!g_cb_mode || !g_have_frame) return 0;
    if (vo == 1) {
        if (event == 1) g_vo1_ev2 = 0;
        else if (event == 2) {
            g_vo1_ev2++;
            if (g_warp_phase > 0 && g_vo1_ev2 == g_warp_phase) {
                vsync_pose_update(0);
                vsync_pose_update(1);
            }
            return 0;
        }
    }
    if (g_cb_event[vo] >= 0 && event != g_cb_event[vo]) return 0;
    int eye = vo;  /* VO0 = eye0 (gdc1), VO1 = eye1 (gdc0) */
    if (g_warp_phase == 0) vsync_pose_update(eye);
    uint8_t *p = g_proc_tpl[eye];
    struct fsnap sn;
    frame_for_eye(eye, &sn);
    uint32_t sw = sn.d[0], shh = sn.d[1];
    uint32_t pa_y = sn.pa[0], pa_u = sn.pa[1], pa_v = sn.pa[2];
    int s3d = g_s3d_cur;
    int s_now = (!g_app && wide_is(g_dp_wide, sn.d[0], sn.d[1])) ? 0
              : (!g_app && sn.d[0] >= 3000 && sn.d[1] >= 360) ? 3
              : (!g_app && sn.d[0] >= 640 && sn.d[1] >= 360) ? g_dp_3d : 0;
    if (s_now == 3) {
        /* Full-SBS (3840x1080): always split into two 1920x1080 eyes */
        int right = eye_is_right(eye);
        sw /= 2;
        if (right) { pa_y += sw; pa_u += sw / 2; pa_v += sw / 2; }
    } else if (s3d && g_dp_3d_method == 0 && s3d == s_now) {
        /* this eye's half of the frame (YUV420P: chroma is half width, half height) */
        int right = eye_is_right(eye);
        if (s3d == 1) {
            sw /= 2;
            if (right) { pa_y += sw; pa_u += sw / 2; pa_v += sw / 2; }
        } else {
            shh /= 2;
            if (right) { pa_y += shh * sn.d[2]; pa_u += (shh / 2) * sn.d[3]; pa_v += (shh / 2) * sn.d[4]; }
        }
    }
    w32(p, 0x0c, sw); w32(p, 0x10, shh);
    w32(p, 0x14, sn.d[2]); w32(p, 0x18, sn.d[3]); w32(p, 0x1c, sn.d[4]);
    if (g_dp_active_display && g_dp_profile == 3 && g_gray_uv_pa) {
        /* E-INK mode (profile 3): feed neutral 0x80 U/V plane -> pure 1920x1080 luma, 0% CPU, 0 text rainbow */
        pa_u = g_gray_uv_pa;
        pa_v = g_gray_uv_pa;
        if (sw > 1920 || shh > 1080) { pa_u = sn.pa[1]; pa_v = sn.pa[2]; }   /* the neutral plane is 1024x540 */
    }
    w32(p, 0x44, pa_y); w32(p, 0x48, pa_u); w32(p, 0x4c, pa_v);
    w32(p, 0x08, sn.fmt);
    if (g_hmode[eye] >= 0) { w32(p, 0x85, (uint32_t)g_hmode[eye]); memcpy(p + 0x89, (const void *)g_h[eye], 36); p[0x84] = (uint8_t)g_hupd[eye]; }
    if (g_proc(p, 0)) cb_proc_err++;
    return 0;
}

static void *g_last_va; static long g_last_sz;
static uint64_t load_mmz(mmz_alloc_t alloc, const char *name) {
    char path[128];
    snprintf(path, sizeof(path), GDCDIR "%s.bin", name);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("missing %s\n", path); return 0; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint64_t pa = 0;
    void *va = NULL;
    int rc = alloc(&pa, &va, name, NULL, (uint32_t)sz);
    if (rc || !va) { printf("MmzAlloc %s rc=%x\n", name, rc); fclose(f); return 0; }
    size_t n = fread(va, 1, sz, f);
    fclose(f);
    printf("%s: %ld bytes -> pa %llx (read %zu)\n", name, sz, (unsigned long long)pa, n);
    g_last_va = va; g_last_sz = sz;
    return pa;
}

#include <fcntl.h>
#include <sys/ioctl.h>
/* EC lens dimming is owned by the launcher alone (hw.c lens_apply), dpgdc never writes it. */

/* VO layer CSC (YUV->RGB). The vendor setting (hw code 1,1) lifts Y=0 to a visible grey on
 * the OLED (panel off = black, Y=0 frame = grey). (2,2) = limited-range input: true black but
 * it expands AGAIN what MiniPlay already expanded (0..16 crushed, >=235 clipped). (4,4) =
 * full-range input: true black, shadows from ~8, highlights to ~250 (user-checked
 * 2026-12-08 on exact-value patches). Value: /usrdata/opt/var/vocsc (0 = leave vendor),
 * default 4, re-read every cycle. Set through the generic
 * /dev/vo ioctl like ar_hal_vo_layer_set_csc: {cmd 1005/1006, len 16, pad, ptr} ->
 * {dev, layer idx, a, b}; both eyes = dev 0/1 layer 0. Re-checked every 3 s because VO
 * re-init restores the vendor value. */
/* HDR shadow compensation (user-calibrated 2026-12-08 by A/B blinking a grey wedge):
 * the boost raises the emission duty 26 -> up to 46, which lifts EVERY level. The OLED gamma
 * knots 2..5 (10 %, 20-30 %, 30-40 %, 50-70 %) are lowered so shadows and midtones keep their
 * factory brightness and only the highlights (knot 6 = 60-90 % and 100 %) get brighter.
 * Full table at duty 46, scaled linearly by (duty-26)/20, none at or below 26. Blue gets
 * 70 % of the delta (equal deltas washed out the COOL tone). The base is read from the device
 * before every write (the getter returns the CT-written table, never our compensated one). */
static const int k_hdr_gk[6] = {0, 0, -22, -30, -38, -38}; /* per knot 0..5 */
static int g_hdr_gamma_f100 = 0; /* last applied scale, percent */
static void hdr_gamma_apply(int duty) {
    int f = duty <= DP_FACTORY_DUTY ? 0 : (duty - DP_FACTORY_DUTY) * 100 / 20;
    if (f > 100) f = 100;
    static const char *nm[2] = {"/dev/oled_ecx348_left", "/dev/oled_ecx348_right"};
    for (int e = 0; e < 2; e++) {
        int fd = open(nm[e], O_RDWR);
        if (fd < 0) continue;
        uint8_t g[21];
        static uint8_t base_saved[2][21], last_written[2][21];
        static int have_written[2];
        if (ioctl(fd, 0x80154f10UL, g) == 0) {
            /* never stack: if the getter ever returns our own last write, use the saved base */
            if (have_written[e] && !memcmp(g, last_written[e], 21)) memcpy(g, base_saved[e], 21);
            else memcpy(base_saved[e], g, 21);
            for (int k = 2; k <= 5; k++)
                for (int ch = 0; ch < 3; ch++) {
                    int i = ch * 7 + k;
                    int d = k_hdr_gk[k] * f / 100;
                    if (ch == 2) d = d * 70 / 100;
                    int x = (int)(int8_t)g[i] + d;
                    if (x < -128) x = -128;
                    if (x > 127) x = 127;
                    g[i] = (uint8_t)x;
                }
            if (ioctl(fd, 0x40154f0fUL, g) == 0) { memcpy(last_written[e], g, 21); have_written[e] = 1; }
        }
        close(fd);
    }
    g_hdr_gamma_f100 = f;
}

struct vo_req { uint32_t cmd, len; uint64_t pad; uint64_t ptr; };
struct vo_csc { uint32_t dev, idx, a, b; };
static int vo_csc_io(int fd, uint32_t cmd, struct vo_csc *c) {
    struct vo_req r = {cmd, 16, 0, (uint64_t)(uintptr_t)c};
    return ioctl(fd, 0xc018410fUL, &r);
}
static void vo_csc_apply(void) {
    uint32_t want = 4;
    FILE *vf = fopen("/usrdata/opt/var/vocsc", "r");
    if (vf) { int v; if (fscanf(vf, "%d", &v) == 1 && v >= 0 && v <= 4) want = (uint32_t)v; fclose(vf); }
    if (!want) return;
    int fd = open("/dev/vo", O_RDWR);
    if (fd < 0) return;
    for (uint32_t dev = 0; dev < 2; dev++) {
        struct vo_csc c = {dev, 0, 0, 0};
        if (vo_csc_io(fd, 1006, &c) == 0 && (c.a != want || c.b != want)) {
            uint32_t oa = c.a, ob = c.b;
            struct vo_csc n2 = {dev, 0, want, want};
            int rc = vo_csc_io(fd, 1005, &n2);
            printf("vo csc dev %u: %u,%u -> %u rc=%d\n", dev, oa, ob, want, rc);
        }
    }
    close(fd);
}
static void *vo_csc_thread(void *arg) {
    (void)arg;
    for (;;) { sleep(3); vo_csc_apply(); }
    return NULL;
}
/* the brightness the launcher keeps for the user: light the panel at it, not at 500 */
static int start_luminance(void) {
    int out = 200, autob = 1;
    if (getenv("LUM")) return atoi(getenv("LUM"));
    FILE *gf = fopen("/usrdata/opt/var/glasses.conf", "r");
    if (gf) {
        char gl[64];
        while (fgets(gl, sizeof gl, gf))
            if (!strncmp(gl, "brightness=", 11)) { int v = atoi(gl + 11); if (v >= 50 && v <= 500) out = v; }
            else if (!strncmp(gl, "auto_brightness=", 16)) autob = atoi(gl + 16);
        fclose(gf);
    }
    if (autob && (gf = fopen("/usrdata/opt/var/lum-last", "r"))) { /* last light-sensor choice */
        int v;
        if (fscanf(gf, "%d", &v) == 1 && v >= 100 && v <= 500) out = v;
        fclose(gf);
    }
    return out;
}
/* app frames: /dev/shm/xreal_frame (see xreal_frame.h); polled every 4 ms */
static void *app_thread(void *arg) {
    (void)arg;
    struct xreal_frame_shm *fs = NULL;
    uint32_t last = 0;
    for (;;) {
        if (!fs) {
            usleep(4000);
            int fd = open(XREAL_FRAME_SHM, O_RDONLY);
            if (fd < 0) { usleep(200000); continue; }
            void *m = mmap(0, 4096, PROT_READ, MAP_SHARED, fd, 0);
            close(fd);
            if (m == MAP_FAILED) { usleep(200000); continue; }
            fs = m;
        }
        int alive = fs->magic == XREAL_FRAME_MAGIC && fs->active && fs->pid > 0 && kill(fs->pid, 0) == 0;
        if (!alive) {
            if (g_app) {
                g_app = 0;
                g_app_gone = 1;   /* main loop puts DP or the black frame back */
                set_dummy();      /* never keep scanning buffers the app is freeing */
                printf("app frame: released\n");
            }
            usleep(4000);
            continue;
        }
        uint32_t s1 = __atomic_load_n(&fs->seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1) || s1 == last) {
            /* Existing publishers still work through the 4 ms fallback. New
             * publishers wake this shared futex, removing the polling delay. */
            struct timespec timeout = {0, 4000000};
            if (syscall(SYS_futex, &fs->seq, FUTEX_WAIT, s1, &timeout, NULL, 0) < 0 &&
                errno != EAGAIN && errno != EINTR && errno != ETIMEDOUT) usleep(4000);
            continue;
        }
        __sync_synchronize();
        uint32_t w = fs->w, h = fs->h, sy = fs->stride_y, sc = fs->stride_c, y = fs->pa_y, u = fs->pa_u, v = fs->pa_v;
        __sync_synchronize();
        if (fs->seq != s1) continue;
        last = s1;
        if (!w || !h || !y || !fs->active) continue;
        frame_wbegin();
        g_dims[0] = w; g_dims[1] = h; g_dims[2] = sy; g_dims[3] = sc; g_dims[4] = sc;
        g_fmt = fs->fmt ? fs->fmt : 2;
        g_cur[0] = y; g_cur[1] = u; g_cur[2] = v;
        frame_wend();
        g_have_frame = 1;
        g_app_pid = (int)fs->pid;
        if (!g_app) { g_app = 1; hdr_maps_clear(); printf("app frame: pid %d %ux%u\n", (int)fs->pid, w, h); }
    }
    return NULL;
}

static int depth_app_is_launcher(int pid)
{
    char cp[48], cm[64] = {0};
    snprintf(cp, sizeof cp, "/proc/%d/comm", pid);
    FILE *f = fopen(cp, "r");
    if (!f) return 0;
    if (fgets(cm, sizeof cm, f)) { /* keep */ }
    fclose(f);
    return strstr(cm, "xreal_launcher") != NULL;
}

static void *depth_thread(void *arg)
{
    (void)arg;
    struct depth3d *ctx = NULL;
    int loaded_model = -1, logged_err = 0, printed_ok = 0;
    unsigned last_seq = 0;
    int64_t next_us = 0, report_us = 0, prep_us = 0, infer_us = 0, forward_us = 0;
    unsigned samples = 0, reused = 0;
    static struct depth_history history;
    int last_level = 0, last_inv = -1;
    int64_t last_good = 0, last_map_us = 0;
    int last_filter = -1;
    int64_t next_check = 0;
    for (;;) {
        int64_t delay = next_us - now_us_dp();
        usleep(delay > 1000 ? (unsigned)delay : 1000);
        int lvl = g_depth3d, mdl = g_depth_model, inv = g_depth_invert;
        int app_pid = g_app ? g_app_pid : 0;
        int active = lvl > 0 && (app_pid || g_dp_3d == 0);
        if (now_us_dp() >= next_check) {
            g_depth_bypass = access("/tmp/depth3d_legacy", F_OK) == 0;
            next_check = now_us_dp() + 500000;
        }
        int filter = g_depth_bypass ? 0 : controls[DC_FILTER];
        if (last_filter != filter) history.valid = 0;
        last_filter = filter;
        if (!active || mdl != loaded_model || lvl != last_level || inv != last_inv) history.valid = 0;
        last_level = lvl; last_inv = inv;
        if (!active) {
            depth_publish(NULL);
            last_seq = 0;
            if (ctx) { depth3d_close(ctx); ctx = NULL; loaded_model = -1; }
            usleep(30000);
            continue;
        }
        /* load the model as soon as the mode is enabled (before the player fills MMZ) */
        if (loaded_model != mdl || !ctx) {
            depth_publish(NULL);
            last_seq = 0;
            if (ctx) { depth3d_close(ctx); ctx = NULL; }
            report_us = 0;
            ctx = depth3d_open(mdl);
            loaded_model = ctx ? mdl : -1;
            if (!ctx) {
                if (!logged_err++) printf("depth3d: model %d open failed\n", mdl);
                depth_publish(NULL); usleep(500000); continue;
            }
            logged_err = 0;
        }
        if (!g_have_frame || !g_depth_mmap || !g_depth_munmap) { depth_publish(NULL); continue; }
        static int previous_pid = -1, launcher;
        if (app_pid != previous_pid) {
            previous_pid = app_pid;
            launcher = app_pid > 0 && depth_app_is_launcher(app_pid);
            history.valid = 0;
            report_us = 0;
            depth_publish(NULL);
            printf("depth3d: source=%s pid=%d\n", launcher ? "menu" : app_pid ? "app" : "DP", app_pid);
        }
        if (launcher) { usleep(10000); continue; }
        uint32_t seq = g_fseq;
        if ((seq & 1) || seq == last_seq) continue;
        __sync_synchronize();
        uint32_t pa[3]; int d[5]; int fmt = g_fmt;
        for (int k = 0; k < 3; k++) pa[k] = g_cur[k];
        for (int k = 0; k < 5; k++) d[k] = (int)g_dims[k];
        __sync_synchronize();
        if (g_fseq != seq) continue;
        last_seq = seq;
        if (!pa[0] || !pa[1] || !pa[2] || d[2] > 8192 || d[3] > 8192 || d[4] > 8192 ||
            fmt != 2 || d[0] != 1920 || d[1] != 1080 || d[2] < 1920 || d[3] < 960 || d[4] < 960) {
            depth_publish(NULL);
            continue;
        }
        int64_t started = now_us_dp();
        next_us = started + 1000000 / depth_bound(DC_RATE, controls[DC_RATE]); /* bound work on 120 Hz DP, always take the latest frame */
        size_t ysz = (size_t)d[2] * d[1], usz = (size_t)d[3] * (d[1] / 2), vsz = (size_t)d[4] * (d[1] / 2);
        /* Pool teardown drains frame readers through hdr_maps_clear(). */
        pthread_mutex_lock(&g_hdr_map_lock);
        if (g_fseq != seq) { pthread_mutex_unlock(&g_hdr_map_lock); continue; }
        const uint8_t *py = g_depth_mmap(pa[0], (uint32_t)ysz);
        const uint8_t *pu = g_depth_mmap(pa[1], (uint32_t)usz);
        const uint8_t *pv = g_depth_mmap(pa[2], (uint32_t)vsz);
        if (!py || py == MAP_FAILED || !pu || pu == MAP_FAILED || !pv || pv == MAP_FAILED) {
            depth_publish(NULL);
            if (py && py != MAP_FAILED) g_depth_munmap((void *)py, (uint32_t)ysz);
            if (pu && pu != MAP_FAILED) g_depth_munmap((void *)pu, (uint32_t)usz);
            if (pv && pv != MAP_FAILED) g_depth_munmap((void *)pv, (uint32_t)vsz);
            pthread_mutex_unlock(&g_hdr_map_lock);
            last_seq = 0;
            continue;
        }
        static float tile_tmp[DEPTH_TILE_N];
        int rc = depth3d_prepare(ctx, py, pu, pv, d[2], d[3], d[4], 1920, 1080);
        g_depth_munmap((void *)py, (uint32_t)ysz);
        g_depth_munmap((void *)pu, (uint32_t)usz);
        g_depth_munmap((void *)pv, (uint32_t)vsz);
        pthread_mutex_unlock(&g_hdr_map_lock);
        /* Input has been copied. Neither HDR nor pool teardown waits on the NPU. */
        int64_t prepared = now_us_dp();
        if (!rc) rc = depth3d_infer(ctx, lvl, inv, tile_tmp, 35, 61);
        int64_t ended = now_us_dp();
        if (!rc && lvl == g_depth3d && mdl == g_depth_model && inv == g_depth_invert
                && (app_pid || !g_dp_3d) && app_pid == (g_app ? g_app_pid : 0) && g_have_frame) {
            if (ended - last_good > 100000) history.valid = 0;
            last_good = ended;
            float dt_map = history.valid && last_map_us ? (started - last_map_us) * 1e-6f : 0.f;
            last_map_us = started;
            if (filter >= 2) {
                for (int i=0;i<DEPTH_TILE_N;i++) tile_tmp[i] = depth_profile(tile_tmp[i],lvl,filter);
            }
            if (filter) depth_stabilize(&history, tile_tmp, lvl,
                                        depth_temporal_for_dt(controls[DC_TIME]*0.01f, dt_map), 0.f);
            float gain = controls[DC_GAIN]*0.01f, plane = controls[DC_PLANE]*0.5f;
            for (int i=0;i<DEPTH_TILE_N;i++) tile_tmp[i] = depth_comfort(tile_tmp[i]*gain - plane);
            if (filter) {
                depth_limit_near(tile_tmp);
                depth_soften(tile_tmp, controls[DC_EDGE]*0.01f);
            }
            depth_publish(tile_tmp);
            if (!report_us || started - report_us > 6000000) {
                report_us = started; samples = reused = 0; prep_us = infer_us = forward_us = 0;
            }
            samples++;
            if (depth3d_reused(ctx)) reused++;
            else forward_us += depth3d_forward_us(ctx);
            prep_us += prepared - started;
            infer_us += ended - prepared;
            if (ended - report_us >= 5000000) {
                unsigned fwd = samples - reused;
                int bar_t, bar_b, sub;
                depth3d_layout(ctx, &bar_t, &bar_b, &sub);
                printf("depth3d: model=%d %.1f maps/s (%u of %u reused a repeated frame) prepare=%.1f ms "
                       "infer+tiles=%.1f ms forward=%.1f ms bars=%d/%d subtitles=%d rows\n",
                       mdl, samples * 1e6 / (ended - report_us), reused, samples, prep_us / (1000.0*samples),
                       infer_us / (1000.0*samples), fwd ? forward_us / (1000.0*fwd) : 0.0, bar_t, bar_b, sub);
                report_us = ended; samples = reused = 0; prep_us = infer_us = forward_us = 0;
            }
            if (!printed_ok++) printf("depth3d: hardware warp tiles active\n");
        } else if (rc) {
            depth_publish(NULL);
            if (!logged_err++) printf("depth3d: tiles rc=%d\n", rc);
        }
        /* rc == 0: level, model, invert or the source changed during this pass. Keep the
         * last map on screen; the next pass applies the change, and the checks at the top
         * of the loop clear the map when the mode is off or the source went away. Clearing
         * it here flattened the picture for one map and moved the screen plane on every
         * setting change. */
    }
    return NULL;
}

static int (*g_vb_destroy)(unsigned);
static int (*g_vb_create)(const void *);
static int g_pool6_released;
static uint64_t g_pool6_bsz;
static uint32_t g_pool6_bcnt;
static void pool6_down(void) {
    if (g_pool6_released || !g_vb_destroy) return;
    int fd = open("/tmp/vb_config_file", O_RDONLY);
    if (fd < 0) return;
    struct { long long id, block_size, block_count, reserved[3]; } rec[16];
    ssize_t n = read(fd, rec, sizeof rec);
    close(fd);
    int cnt = n > 0 ? (int)(n / (ssize_t)sizeof rec[0]) : 0;
    for (int i = 0; i < cnt; i++) {
        if (rec[i].id == 6 && rec[i].block_count > 0) {
            hdr_maps_clear();   /* stop the scene thread from reading pool 6 after destroy */
            if (g_vb_destroy(6) == 0) {
                g_pool6_bsz = (uint64_t)rec[i].block_size;
                g_pool6_bcnt = (uint32_t)rec[i].block_count;
                g_pool6_released = 1;
                printf("DP paused: pool 6 released (+%llu KB MMZ)\n",
                       (unsigned long long)(g_pool6_bsz * g_pool6_bcnt / 1024));
            }
            break;
        }
    }
}
static void pool6_up(void) {
    if (!g_pool6_released || !g_vb_create) return;
    struct { uint64_t block_size; uint32_t block_count, remap_mode; char zone[24]; } cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.block_size = g_pool6_bsz;
    cfg.block_count = g_pool6_bcnt;
    int id = g_vb_create(&cfg);
    g_pool6_released = 0;
    hdr_maps_clear();
    printf("DP resumed: pool 6 recreated as %d\n", id);
}

/* Move the OLED scan window of both eyes by h,v pixels from the unit's own (calibrated) position.
 * Straight to the panel driver: media_service accepts NRDisplaySetPixelOffset but does nothing
 * with it (2026-12-24). The registers latch on a frame, an immediate read shows the old value. */
static int oled_shift(int h, int v) {
    static const char *const dev[2] = {"/dev/oled_ecx348_left", "/dev/oled_ecx348_right"};
    static const char *const keep = "/tmp/oled-orbit-base";   /* survives a dpgdc restart, not a reboot */
    static uint8_t base[4];
    static int have;
    int fd[2] = {open(dev[0], O_RDWR | O_CLOEXEC), open(dev[1], O_RDWR | O_CLOEXEC)}, rc = -1;
    if (fd[0] < 0 || fd[1] < 0) goto out;
    if (!have) {
        FILE *f = fopen(keep, "rb");
        have = f && fread(base, 1, 4, f) == 4;
        if (f) fclose(f);
        if (!have) {
            for (int e = 0; e < 2; e++)
                if (ioctl(fd[e], 0x80014f15UL, &base[e * 2]) || ioctl(fd[e], 0x80014f16UL, &base[e * 2 + 1])) goto out;
            for (int i = 0; i < 4; i++) base[i] &= 63;
            if (!(f = fopen(keep, "wb"))) goto out;
            fwrite(base, 1, 4, f);
            fclose(f);
            have = 1;
        }
    }
    rc = 0;
    for (int e = 0; e < 2; e++) {
        uint8_t x = (uint8_t)(base[e * 2] + h) & 63, y = (uint8_t)(base[e * 2 + 1] + v) & 63;
        if (ioctl(fd[e], 0x40014f13UL, &x) || ioctl(fd[e], 0x40014f14UL, &y)) rc = -1;
    }
out:
    for (int e = 0; e < 2; e++) if (fd[e] >= 0) close(fd[e]);
    return rc;
}

int main(void) {
    /* The pose worker polls asynchronously. Load colour before the first frame. */
    FILE *startup = fopen("/usrdata/xreal_launcher.conf", "r");
    if (startup) {
        char line[128];
        while (fgets(line, sizeof line, startup)) {
            int v;
            if (sscanf(line, "color_tone=%d", &v) == 1 && v >= 0 && v <= 2) g_color_tone = v;
            if (sscanf(line, "dp_profile=%d", &v) == 1 && v >= 0 && v <= 5) g_dp_profile = v;
            if (sscanf(line, "dp_hdr=%d", &v) == 1) g_dp_hdr = v;
            if (sscanf(line, "night_filter=%d", &v) == 1 && v >= 0 && v < NIGHT_LEVELS) g_night = v;
        }
        fclose(startup);
    }
    { pthread_t th; pthread_create(&th, NULL, ctl_thread, NULL); pthread_detach(th); }
    setvbuf(stdout, NULL, _IONBF, 0);
    void *lib = dlopen(LIB, RTLD_NOW | RTLD_GLOBAL);
    if (!lib) { printf("dlopen: %s\n", dlerror()); return 2; }
    int (*get)(void *, int) = dlsym(lib, "NRDpGetFrame");
    int (*rel)(void *) = dlsym(lib, "NRDpReleaseFrame");
    int (*irq)(int) = dlsym(lib, "NRDpSetDataInterruptEnable");
    int (*gdc_init)(const void *) = dlsym(lib, "NRGdcInit");
    int (*gdc_proc)(const void *, int) = dlsym(lib, getenv("DOB") ? "NRGdcProcessDiscardOnBusy" : "NRGdcProcess");
    int (*sys_init)(void) = dlsym(lib, "AR_MPI_SYS_Init");
    g_vb_destroy = dlsym(lib, "AR_MPI_VB_DestroyPool");
    g_vb_create = dlsym(lib, "AR_MPI_VB_CreatePool");
    mmz_alloc_t alloc = (mmz_alloc_t)dlsym(lib, "AR_MPI_SYS_MmzAlloc");
    void *msys = dlopen("/usr/lib/libmpi_sys.so", RTLD_NOW | RTLD_GLOBAL);
    mmz_alloc_t alloc_cached = msys ? (mmz_alloc_t)dlsym(msys, "AR_MPI_SYS_MmzAlloc_Cached") : NULL;
    g_mmz_flush = msys ? dlsym(msys, "AR_MPI_SYS_MmzFlushCache") : NULL;
    if (msys) {
        g_sys_mmap = (void *(*)(uint64_t, uint32_t))dlsym(msys, "AR_MPI_SYS_Mmap");
        g_sys_munmap = (int (*)(void *, uint32_t))dlsym(msys, "AR_MPI_SYS_Munmap");
    }
    if (!getenv("NOHDR")) { pthread_t th; if (pthread_create(&th, NULL, hdr_scene_thread, NULL) == 0) pthread_detach(th); }
    { pthread_t th; if (pthread_create(&th, NULL, vo_csc_thread, NULL) == 0) pthread_detach(th); }
    if (!alloc_cached || !g_mmz_flush) { alloc_cached = alloc; g_mmz_flush = NULL; }

    { void *mc = msys ? dlsym(msys, "AR_MPI_SYS_MmapCache") : NULL;
      g_depth_mmap = mc ? (void *(*)(uint64_t, uint32_t))mc : g_sys_mmap; }
    g_depth_munmap = g_sys_munmap;
    if (!get || !rel || !irq || !gdc_init || !gdc_proc || !alloc) { printf("missing symbols\n"); return 2; }

    uint8_t *base = (uint8_t *)get - OFF_GETFRAME;
    if (r32(base + OFF_GETFRAME, 0) != 0xa9be7bfd || r32(base + OFF_FETCH, 0) != 0xd10803ff) {
        printf("unexpected libdisplayservice build, abort\n");
        return 3;
    }
    uint8_t *ctx = **(uint8_t ***)(base + OFF_GOT_CTX);
    if (!ctx) { printf("no ctx\n"); return 4; }
    if (sys_init) printf("AR_MPI_SYS_Init rc=%d\n", sys_init());

    uint8_t init[2][sizeof(tpl_init0)], proc[2][sizeof(tpl_proc0)];
    memcpy(init[0], tpl_init0, sizeof(tpl_init0));
    memcpy(init[1], tpl_init1, sizeof(tpl_init1));
    memcpy(proc[0], tpl_proc0, sizeof(tpl_proc0));
    memcpy(proc[1], tpl_proc1, sizeof(tpl_proc1));
    for (int e = 0; e < 2; e++) {
        char n[16];
        snprintf(n, sizeof(n), "warp%d", e);
        uint64_t warp = load_mmz(alloc_cached, n);
        g_warp_va[e][0] = (float *)g_last_va; g_warp_pa[e][0] = warp; g_warp_n = (int)(g_last_sz / 4);
        g_warp_base[e] = malloc(g_last_sz); if (g_warp_base[e] && g_last_va) memcpy(g_warp_base[e], g_last_va, g_last_sz);
        if (g_mmz_flush && g_last_va) g_mmz_flush(warp, g_last_va, (uint32_t)g_last_sz);
        for (int r = 1; r < WARP_RING; r++) {
            uint64_t wb = 0; void *vb = NULL;
            snprintf(n, sizeof(n), "warp%d_%d", e, r);
            if (alloc_cached(&wb, &vb, n, NULL, (uint32_t)g_last_sz) == 0 && vb && g_warp_base[e]) {
                memcpy(vb, g_warp_base[e], g_last_sz);
                if (g_mmz_flush) g_mmz_flush(wb, vb, (uint32_t)g_last_sz);
                g_warp_va[e][r] = (float *)vb;
                g_warp_pa[e][r] = wb;
            }
        }
        snprintf(n, sizeof(n), "mesh%d", e);
        uint64_t mesh = load_mmz(alloc, n);
        if (mesh && g_last_va && g_last_sz >= (long)sizeof g_mesh[e]) {
            memcpy(g_mesh[e], g_last_va, sizeof g_mesh[e]);
            g_mesh_ok[e] = 1;
            for (int i = 0; i < WARP_MATS * 2; i++)
                if (!(fabsf(g_mesh[e][i]) < 8192.f)) g_mesh_ok[e] = 0;
        }
        snprintf(n, sizeof(n), "weight%d", e);
        uint64_t weight = load_mmz(alloc, n);
        if (!warp || !mesh || !weight) return 5;
        w64(init[e], 0x21, warp);
        w64(init[e], 0x2d, mesh);
        w64(init[e], 0x39, weight);
        w64(proc[e], 0xb9, mesh);
        if (!getenv("HOMOGRAPHY")) {
            /* Pilot's warm-up frames use homography mode (+0x85 = 1) with a degenerate
             * matrix -> black.  Its real low-delay frames use the warp table: GDC regs
             * +0x60 bit0 = 0 and +0x64 = warp phys.  Select warp mode. */
            w32(proc[e], 0x85, 0);
        }
    }

    /* frame source without VO init (same trick as dpgrab) */
    if (!getenv("OWNER")) {
        *(uint32_t *)(ctx + 0x1180) = 1;
        *(void **)(ctx + 0x1590) = base + OFF_FETCH;
    }

    for (int o = 0; o < 0x40; o += 16) {
        printf("ctx11c0 +%02x:", o);
        for (int i = 0; i < 16; i++) printf(" %02x", ctx[0x11c0 + o + i]);
        printf("\n");
    }
    if (getenv("CTXFILE")) { /* overwrite ctx+0x11c0 with Pilot's bytes */
        FILE *cf = fopen(getenv("CTXFILE"), "rb");
        if (cf) { size_t n = fread(ctx + 0x11c0, 1, 0x40, cf); fclose(cf); printf("ctx11c0 from file: %zu bytes\n", n); }
    }
    if (getenv("VOFLAG")) {
        /* libmpi_vo keeps a per-process "dev enabled" flag (g_vo_wrapper + dev*0x1c1f8 + 0x1c);
         * VO was enabled by Pilot's process, so ours says "not enabled" (0x800f8108)
         * and never reaches the driver. */
        void *vo = dlopen("/usr/lib/libmpi_vo.so", RTLD_NOW | RTLD_GLOBAL);
        uint8_t *g = vo ? dlsym(vo, "g_vo_wrapper") : NULL;
        int (*dis_lb)(int) = vo ? dlsym(vo, "AR_MPI_VO_DisableLineBuffer") : NULL;
        if (g && dis_lb) {
            dis_lb(7); /* invalid dev: only runs the wrapper's lazy init */
            for (int d = 0; d < 2; d++) {
                uint8_t *dc = g + (size_t)d * 0x1c1f8;
                printf("vo dev%d: inited=%u fd=%d enabled=%u -> 1\n", d, *(uint32_t *)g, *(int32_t *)(dc + 0x18), *(uint32_t *)(dc + 0x1c));
                *(uint32_t *)(dc + 0x1c) = 1;
            }
        } else printf("g_vo_wrapper not found\n");
    }
    for (int e = 0; e < 2; e++) {
        printf("NRGdcInit(%d) rc=%d\n", e, gdc_init(init[e]));
        uint32_t *wreg = (uint32_t *)(base + 0x318a0 + e * 0x270 + 0xf4);
        int all_ok = (*wreg == (uint32_t)g_warp_pa[e][0]);
        for (int r = 1; r < WARP_RING; r++) if (!g_warp_va[e][r]) all_ok = 0;
        if (all_ok) {
            g_warp_reg[e] = wreg;
            printf("eye%d: 4-buffer warp ring active (%x %x %x %x)\n", e,
                   (uint32_t)g_warp_pa[e][0], (uint32_t)g_warp_pa[e][1],
                   (uint32_t)g_warp_pa[e][2], (uint32_t)g_warp_pa[e][3]);
        }
    }
    int owner = getenv("OWNER") != NULL;
    if (owner) {
        /* Pilot-free boot: do exactly what Pilot does (captured by gdchook):
         * NRGdcInit x2 (done above) -> NRDisplayConfigService({4,0x280,1}) ->
         * two warm-up NRGdcProcess per eye on a 64x36 dummy -> DP frame loop.
         * Pilot never calls NRDpSetDataInterruptEnable. */
        int (*conf)(const uint32_t *) = dlsym(lib, "NRDisplayConfigService");
        uint32_t cfg[3] = {4, 0x280, 1};
        if (getenv("CFG1")) cfg[1] = atoi(getenv("CFG1"));
        if (getenv("CFG2")) cfg[2] = atoi(getenv("CFG2"));
        int rc = conf(cfg);
        printf("NRDisplayConfigService(%u,%u,%u) rc=%d vo_ready=%u fetch=%p\n", cfg[0], cfg[1], cfg[2], rc,
               *(uint32_t *)(ctx + 0x1180), *(void **)(ctx + 0x1590));
        if (rc) _exit(6);
        int (*setcb)(void *, void *, void *, int) = dlsym(lib, "NRDisplaySetCallback");
        g_proc = gdc_proc;
        memcpy(g_proc_tpl[0], proc[0], sizeof(tpl_proc0));
        memcpy(g_proc_tpl[1], proc[1], sizeof(tpl_proc1));
        g_cb_mode = getenv("CBMODE") != NULL;
        if (getenv("CBEV0")) g_cb_event[0] = atoi(getenv("CBEV0"));
        if (getenv("CBEV1")) g_cb_event[1] = atoi(getenv("CBEV1"));
        if (setcb) printf("NRDisplaySetCallback rc=%d (cbmode %d ev %d/%d)\n", setcb((void *)vo_cb, NULL, NULL, 1), g_cb_mode, g_cb_event[0], g_cb_event[1]);
        if (!*(void **)(ctx + 0x1590)) *(void **)(ctx + 0x1590) = base + OFF_FETCH;
        uint64_t dpa = 0; void *dva = NULL;
        if (alloc(&dpa, &dva, "DummyYUV", NULL, 4096) || !dva) { printf("dummy alloc failed\n"); _exit(7); }
        g_dummy_pa = (uint32_t)dpa;
        /* proper 64x36 YUV420P black: Y 64*36 at 0, U 32*18 at 2304, V at 2880 */
        memset(dva, 0x00, 2304);   /* full range black */
        memset((uint8_t *)dva + 2304, 0x80, 4096 - 2304);
        /* 1024x540 neutral chroma plane (540 KB) for 0-CPU monochrome READING mode */
        {
            uint64_t gpa = 0; void *gva = NULL;
            const uint32_t gsz = 1024u * 540u;
            if (alloc(&gpa, &gva, "GrayUV", NULL, gsz) == 0 && gva) {
                memset(gva, 0x80, gsz);
                g_gray_uv_pa = (uint32_t)gpa;
                printf("GrayUV: %u bytes -> pa %x\n", gsz, g_gray_uv_pa);
            }
        }
        const unsigned char *dt[2][2] = {{tpl_dummy1_e0, tpl_dummy1_e1}, {tpl_dummy2_e0, tpl_dummy2_e1}};
        for (int n = 0; n < 2; n++)
            for (int e = 0; e < 2; e++) {
                uint8_t d[sizeof(tpl_dummy1_e0)];
                memcpy(d, dt[n][e], sizeof(d));
                memset(d + 0x50, 0, 0x34);   /* Pilot's own pointers: not read by the lib */
                w32(d, 0x44, (uint32_t)dpa);
                w32(d, 0x48, (uint32_t)dpa + 2304);
                w32(d, 0x4c, (uint32_t)dpa + 2880);
                w32(d, 0x14, 64); w32(d, 0x18, 32); w32(d, 0x1c, 32); /* strides */
                if (!getenv("HOMOGRAPHY")) w32(d, 0x85, 0);  /* warp mode, same as real frames */
                w64(d, 0xb9, r64(proc[e], 0xb9));
                printf("warm-up %d eye %d rc=%d\n", n, e, gdc_proc(d, 0));
            }
        if (!getenv("NOPIPE")) {
            /* Pilot's NRDisplaySetPipelineInfo: restarts VO with the real config
             * (log: "update vo config: 1920x1080@120 ... restart_vo_and_vi ... resume gdc0/1") */
            int (*pipe)(void *) = dlsym(lib, "NRDisplaySetPipelineInfo");
            static uint8_t pi[0xa0];
            memset(pi, 0, sizeof pi);
            w32(pi, 0x40, getenv("PIPE40") ? atoi(getenv("PIPE40")) : 4);
            w32(pi, 0x44, 1);
            static const uint8_t tail[] = {0x01, 0x02, 0, 0, 0, 0x01, 0, 0, 0, 0, 0, 0, 0, 0x80, 0x02, 0, 0, 0x01, 0, 0};
            memcpy(pi + 0x80, tail, sizeof tail);
            printf("NRDisplaySetPipelineInfo rc=%d\n", pipe ? pipe(pi) : -99);
        }
    }
    if (!owner && !getenv("NOLINES64")) {
        /* Pilot's param blocks have lines64 = 1 at eye+0x1bc (set_gdc_lines64_param);
         * our process guessed 0 from VO, which mismatches the running VO line buffer. */
        for (int e = 0; e < 2; e++) {
            uint32_t *l64 = (uint32_t *)(base + 0x318a0 + e * 0x270 + 0x1bc);
            printf("eye%d lines64 %u -> 1\n", e, *l64);
            *l64 = 1;
        }
    }
    { pthread_t th; pthread_create(&th, NULL, warp_thread, NULL); pthread_detach(th); }
    { pthread_t th; if (!pthread_create(&th, NULL, depth_thread, NULL)) pthread_detach(th); else fprintf(stderr, "depth3d: thread creation failed\n"); }
    if (getenv("EYESYNC_US")) g_eyesync_us = atoll(getenv("EYESYNC_US"));
    g_3dof = getenv("NO3DOF") == NULL; g_conv = getenv("CONV") ? atoi(getenv("CONV")) : 28; if (getenv("TAU")) g_tau = atof(getenv("TAU"));
    { pthread_t th; pthread_create(&th, NULL, posecast_thread, NULL); pthread_detach(th); }
    { pthread_t th; pthread_create(&th, NULL, pose_thread, NULL);
    { pthread_t at; pthread_create(&at, NULL, app_thread, NULL); } pthread_detach(th); }
    if (getenv("CFGTEST")) {
        int (*cfg)(void *) = dlsym(lib, "AR_MPI_GDC_ADV_Config");
        int (*start)(void *) = dlsym(lib, "AR_MPI_GDC_ADV_Start");
        int (*stop)(int) = dlsym(lib, "AR_MPI_GDC_ADV_Stop");
        for (int e = 0; e < 2; e++) {
            uint8_t *blk = base + 0x318a0 + e * 0x270;
            int id = *(int *)blk;
            uint32_t *b32 = (uint32_t *)blk;
            if (!b32[0x14 / 4]) { b32[0x14 / 4] = 1920; b32[0x18 / 4] = 1080; }
            printf("eye%d in %ux%u out %ux%u\n", e, b32[0x14 / 4], b32[0x18 / 4], b32[0x74 / 4], b32[0x78 / 4]);
            errno = 0; int crc = cfg(blk); printf("eye%d gdc%d: Config rc=%x errno=%d (%s)\n", e, id, crc, errno, strerror(errno));
            if (getenv("CFGSTOP")) {
                printf("  Stop rc=%x\n", stop(id));
                printf("  Config rc=%x\n", cfg(blk));
                printf("  Start rc=%x\n", start(blk));
            }
        }
    }
    if (!owner) printf("NRDpSetDataInterruptEnable(1) rc=%d\n", irq(1));
    int (*scr)(int) = dlsym(lib, "NRDisplaySetScreenEnableBsp");
    int (*lum)(int) = dlsym(lib, "NRDisplaySetLuminanceValue");
    int (*set_duty)(int) = dlsym(lib, "NRDisplaySetDutyValue");
    int (*set_ct)(int, int, int) = dlsym(lib, "NRDisplaySetColorTemperature");
    int (*set_gamma)(int) = dlsym(lib, "NRDisplaySetGammaEnable");
    int (*get_ct_base)(uint8_t, uint16_t, int8_t, int8_t, int *, int *) = dlsym(lib, "NRDisplayGetColorTemperatureBaseline");
    {   /* Diagnostics only: log the factory per-eye white-point baseline (Pilot's source for the
         * per-eye ColorTemperature) in a detached thread, so a blocking IPC never stalls this loop. */
        static void *s_lib; s_lib = lib;
        pthread_t ctb;
        if (pthread_create(&ctb, NULL, ct_baseline_log_thread, s_lib) == 0) pthread_detach(ctb);
    }
    int (*set_filter)(int) = dlsym(lib, "NRDpSetDataFilterModeBsp");
    int sharp_now = 0, shift_step = 0;
    unsigned shift_done = 0;
    int screen_done = 0;
    int last_dp_live = -1;

    int secs = getenv("SECS") ? atoi(getenv("SECS")) : 30;
    int hold = getenv("HOLD") ? atoi(getenv("HOLD")) : 2;
    int tmo = getenv("TMO") ? atoi(getenv("TMO")) : 100;
    if (hold < 0) hold = 0;
    if (hold > 6) hold = 6;
    int reset_first = getenv("RESET1") != NULL;

    static uint8_t fr[8][1024] __attribute__((aligned(16)));
    int ring = hold + 1, head = 0, held = 0;
    double t0 = now_ms(), last = t0;
    int frames = 0, fails = 0, perr = 0, window = 0;
    int consec = 0, paused = 0;
    double next_ctl = 0;
    while (secs <= 0 || now_ms() - t0 < secs * 1000.0) {
        /* /tmp/dp.mode: "off" = pause (apps/films get the memory and the display),
         * anything else or missing = DP on.  Checked 5x per second. */
        if (now_ms() >= next_ctl) {
            next_ctl = now_ms() + 200;
            char m[8] = ""; FILE *mf = fopen("/tmp/dp.mode", "r");
            if (mf) { if (!fgets(m, sizeof m, mf)) m[0] = 0; fclose(mf); }
            else if (getenv("DP0")) snprintf(m, sizeof m, "%s", getenv("DP0"));   /* boot default */
            int want_pause = !strncmp(m, "off", 3);
            if (want_pause && !paused) {
                paused = 1;
                if (g_dummy_pa) { /* GDC scans a black 64x36 frame instead of buffers we give back */
                    if (!g_app) set_dummy();   /* (an app frame on screen stays) */
                    usleep(50000);   /* let the next VO events pick the dummy up */
                }
                for (int k = 0; k < held; k++) rel(fr[(head + ring - 1 - k) % ring]);
                held = 0;
                printf("DP paused: frames released, dpisp off rc=%d\n", irq(0));
                usleep(50000);
                pool6_down();
            } else if (!want_pause && paused) {
                paused = 0; consec = 0;
                pool6_up();
                printf("DP resumed: dpisp on rc=%d\n", irq(1));
            }
        }
        if (g_app_gone) { g_app_gone = 0; if (paused) set_dummy(); }
        /* Only on a change, and not before the first frames: the service keeps the mode and
         * loads it again itself whenever dpisp restarts. */
        if (g_dp_sharp != sharp_now && (paused || frames > 5)) {
            sharp_now = g_dp_sharp;
            printf("dp: sharpness %d -> filter mode %d\n", sharp_now, dp_sharp_apply(set_filter, sharp_now));
        }
        if (screen_done && (g_pixel_shift ? g_shift_req != shift_done : shift_step != 0)) {
            /* one pixel round a 2x2 square, both eyes alike (stereo); off = back to the start */
            static const int8_t sq[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
            shift_done = g_shift_req;
            shift_step = g_pixel_shift ? (shift_step + 1) % 4 : 0;
            int rc = oled_shift(sq[shift_step][0], sq[shift_step][1]);
            printf("dp: pixel shift step %d rc=%d\n", shift_step, rc);
        }
        {   /* Hardware display profile: colour temperature per profile, factory duty/gamma,
             * HDR Boost = extra OLED emission duty only while a video app is on screen and the
             * room is not dark (in the dark it only costs battery and crushes nothing useful). */
            int active_disp = (!paused || g_app);
            g_dp_active_display = active_disp;
            static int64_t boost_check_ms;
            static int boost_on = 0;
            /* Fixed reference in the flat part of each panel's calibration curve. */
            enum { CT_REFERENCE = 160 };
            static int64_t retry_ct_ms;
            int64_t tnow = now_ms_dp();
            if (tnow - boost_check_ms >= 2000) {
                boost_check_ms = tnow;
                int want = 0;
                int is_player = 0;
                if (g_app && g_app_pid > 0) {
                    char cp[48], cm[32] = {0};
                    snprintf(cp, sizeof cp, "/proc/%d/comm", (int)g_app_pid);
                    FILE *cf = fopen(cp, "r");
                    if (cf) { if (fgets(cm, sizeof cm, cf)) is_player = !strncmp(cm, "xreal_miniplay", 14); fclose(cf); }
                }
                /* dynamic HDR: films in our player and DP sources (games); not the launcher menu */
                if (g_dp_hdr && active_disp && (is_player || (!g_app && !paused))) want = 1;
                if (want != boost_on) {
                    /* duty only: rewriting the unchanged white point here was a visible extra step */
                    boost_on = want;
                    if (!want && set_duty) (void)set_duty(DP_FACTORY_DUTY);
                }
            }
            /* Keep expensive HDR work out of the phone OTG startup window. */
            static int settled = 0;
            static int64_t settle_check_ms = 0;
            if (!settled && tnow - settle_check_ms >= 2000) {
                settle_check_ms = tnow;
                double up = 0;
                FILE *uf = fopen("/proc/uptime", "r");
                if (uf) { if (fscanf(uf, "%lf", &up) != 1) up = 0; fclose(uf); }
                if (up >= HDR_SETTLE_S) {
                    settled = 1;
                }
            }
            g_hdr_want = settled && boost_on;
            {   /* follow the scene: duty only, ~4 Hz at most, the rest of the profile stays */
                static int64_t hdr_set_ms;
                static int hdr_applied = -1;
                int d = g_hdr_scene_duty;
                static int64_t hdr_gamma_ms;
                if (settled && boost_on && d > 0 && d != hdr_applied && tnow - hdr_set_ms >= 250 && set_duty) {
                    hdr_set_ms = tnow;
                    hdr_applied = d;
                    (void)set_duty(d);
                    hdr_gamma_apply(d);
                    hdr_gamma_ms = tnow;
                } else if (!boost_on) {
                    hdr_applied = -1;
                    if (g_hdr_gamma_f100) hdr_gamma_apply(DP_FACTORY_DUTY); /* back to factory knots */
                } else if (hdr_applied > DP_FACTORY_DUTY && tnow - hdr_gamma_ms >= 2000) {
                    /* re-assert: a luminance/CT change in displayservice rewrites the knots */
                    hdr_gamma_apply(hdr_applied);
                    hdr_gamma_ms = tnow;
                }
            }
            if (active_disp != last_dp_live || g_dp_profile_dirty || (retry_ct_ms && tnow >= retry_ct_ms)) {
                last_dp_live = active_disp;
                g_dp_profile_dirty = 0;
                int duty_v = DP_FACTORY_DUTY, ct1 = -7, ct2 = -7, gam = 1;
                if (active_disp) {
                    /* pilot_default_config color_temperature_offset_list, added to the per-eye factory
                     * baseline (NRDisplayGetColorTemperatureBaseline at a fixed reference luminance):
                     * 5000K=(32,28) 5500K=(19,17) 6500K=(0,0) 7000K=(-7,-7) 7500K=(-13,-13).
                     * Measured: Pilot's default look = baseline(500) + (-7,-7) on both eyes.
                     * 0=OFF / 1=WORK / 4=CINEMA = factory look, 2=READING 5500K,
                     * 3=E-INK 5000K (+luma only), 5=GAMING 7500K.
                     * Duty stays at the factory 26 for every profile: the old 45..70 only burnt
                     * battery and added motion persistence in CINEMA; brightness belongs to ALS. */
                    static const int p_ct1[6]  = {-7, -7, 19, 32, -7, -13};
                    static const int p_ct2[6]  = {-7, -7, 17, 28, -7, -13};
                    int p = g_dp_profile; if (p < 0 || p > 5) p = 0;
                    ct1 = p_ct1[p];
                    ct2 = p_ct2[p];
                    if (settled && boost_on && g_hdr_scene_duty > 0) duty_v = g_hdr_scene_duty;
                }
                /* Color Tone (user preference, all non-warm profiles and the neutral state):
                 * factory look ~7000K (-7,-7) -> COOL 8000K (-18,-19) -> COLD 10000K (-33,-35) */
                if (g_dp_profile != 2 && g_dp_profile != 3) {
                    static const int k_tone_dx[3] = {0, -11, -26}, k_tone_dy[3] = {0, -12, -28};
                    int t = g_color_tone; if (t < 0 || t > 2) t = 0;
                    ct1 += k_tone_dx[t];
                    ct2 += k_tone_dy[t];
                }
                night_ct(g_night, &ct1, &ct2);
                if (set_duty) (void)set_duty(duty_v);
                if (set_ct) {
                    /* The offsets are RELATIVE to the per-eye factory white point; the old code applied
                     * them bare, losing the calibration and leaving the eyes ~10 apart. */
                    int base[2][2] = {{-33, -36}, {-25, -31}};
                    retry_ct_ms = 0;
                    for (int e = 0; e < 2; e++) {
                        int bx = 0, by = 0;
                        if (get_ct_base &&
                            get_ct_base((uint8_t)e, CT_REFERENCE, 0, 0, &bx, &by) == 0 &&
                            bx > -100 && bx < 100 && by > -100 && by < 100) {
                            base[e][0] = bx; base[e][1] = by;
                        } else if (get_ct_base) {
                            retry_ct_ms = tnow + 2000;
                        }
                        int x = base[e][0] + ct1, y = base[e][1] + ct2;
                        int rc = set_ct((uint8_t)e, x, y);
                        if (rc) retry_ct_ms = tnow + 2000;
                        printf("dp: eye%d white=(%d,%d) rc=%d\n", e, x, y, rc);
                    }
                }
                if (set_gamma) (void)set_gamma(gam);
                /* CT rewrote the knots: compensate again for the duty just set */
                if (g_hdr_gamma_f100 || duty_v > DP_FACTORY_DUTY) hdr_gamma_apply(duty_v);
                printf("dp: applied %s (tone=%d prof=%d hdr=%d boost=%d duty=%d ct=%+d,%+d fixed_ref=%d gamma=%d)\n",
                       active_disp ? "profile" : "neutral", g_color_tone, g_dp_profile, g_dp_hdr, boost_on, duty_v, ct1, ct2, CT_REFERENCE, gam);
            }
        }
        if (!screen_done && g_app && !getenv("NOSCREEN")) {
            screen_done = 1;
            vo_csc_apply();
            int v = start_luminance();
            if (lum) printf("NRDisplaySetLuminanceValue(%d) [app] rc=%d\n", v, lum(v));
            if (scr) printf("NRDisplaySetScreenEnableBsp(1) [app] rc=%d\n", scr(1));
            if (lum) (void)lum(v);
        }
        if (paused) { usleep(100000); continue; }
        uint8_t *f = fr[head];
        memset(f, 0, 1024);
        if (get(f, tmo) != 0) {
            fails++;
            /* another libdisplayservice client exiting leaves dpisp stuck (no frames until it is
             * cycled); stop + start it, the frames we held were force-released by the service */
            if (++consec == 4) {
                printf("DP: %d get fails in a row -> dpisp off/on\n", consec);
                irq(0); usleep(300000); irq(1);
                held = 0; consec = 0;
            }
            continue;
        }
        consec = 0;
        if (g_cb_mode && !g_app) {
            frame_wbegin();
            g_dims[0] = r32(f, 4); g_dims[1] = r32(f, 8); g_dims[2] = r32(f, 0x70); g_dims[3] = r32(f, 0x74); g_dims[4] = r32(f, 0x78);
            g_fmt = 2;
            g_cur[0] = (uint32_t)r64(f, 0x28); g_cur[1] = (uint32_t)r64(f, 0x30); g_cur[2] = (uint32_t)r64(f, 0x38);
            frame_wend();
            g_have_frame = 1;
        }
        dp_shm_publish(r32(f, 4), r32(f, 8), r32(f, 0x70), r32(f, 0x74),
                       (uint32_t)r64(f, 0x28), (uint32_t)r64(f, 0x30), (uint32_t)r64(f, 0x38),
                       (uint32_t)frames);
        for (int e = 0; e < 2 && !g_cb_mode; e++) {
            uint8_t *p = proc[e];
            w32(p, 0x0c, r32(f, 4));      /* w */
            w32(p, 0x10, r32(f, 8));      /* h */
            w32(p, 0x14, r32(f, 0x70));   /* stride Y */
            w32(p, 0x18, r32(f, 0x74));   /* stride U */
            w32(p, 0x1c, r32(f, 0x78));   /* stride V */
            w32(p, 0x44, (uint32_t)r64(f, 0x28));
            w32(p, 0x48, (uint32_t)r64(f, 0x30));
            w32(p, 0x4c, (uint32_t)r64(f, 0x38));
            int rc = gdc_proc(p, (reset_first && frames == 0) ? 1 : 0);
            if (rc && perr++ < 5) printf("NRGdcProcess(eye %d) rc=%d frame %d\n", e, rc, frames);
        }
        if (frames == 5 && getenv("PDUMP")) {
            FILE *o = fopen(getenv("PDUMP"), "wb");
            if (o) { fwrite(base + 0x31690, 1, 0x800, o); fclose(o); printf("param blocks dumped\n"); }
        }
        frames++;
        window++;
        if (!screen_done && frames == 3 && !getenv("NOSCREEN")) {
            screen_done = 1;
            /* brightness, duty and black level first, the panel last: nothing changes in view */
            vo_csc_apply();
            { int (*duty)(int) = dlsym(lib, "NRDisplaySetDutyValue"); if (duty) printf("duty rc=%d\n", duty(DP_FACTORY_DUTY)); }
            int v = start_luminance();
            if (lum) printf("NRDisplaySetLuminanceValue(%d) rc=%d\n", v, lum(v));
            if (scr) printf("NRDisplaySetScreenEnableBsp(1) rc=%d\n", scr(1));
            if (lum) (void)lum(v); /* again: the first one may be dropped while the panel is off */
        }
        head = (head + 1) % ring;
        if (held < hold) held++;
        else rel(fr[head]); /* oldest one: GDC no longer scans it */
        double t = now_ms();
        if (t - last >= 5000) {
            printf("t=%.0fs %.1f fps, fails %d, proc errors %d, cb vo0 e1/2/4 %d/%d/%d vo1 %d/%d/%d cberr %d\n", (t - t0) / 1000, window * 1000.0 / (t - last), fails, perr,
                   cb_count[0][1], cb_count[0][2], cb_count[0][4], cb_count[1][1], cb_count[1][2], cb_count[1][4], cb_proc_err);
            static unsigned previous[2];
            unsigned left = eye_frames[0], right = eye_frames[1];
            printf("DP sequence: %.1f/%.1f frames/s skips total=%u/%u\n",
                   (left-previous[0])*1000.0/(t-last), (right-previous[1])*1000.0/(t-last),
                   eye_skips[0], eye_skips[1]);
            previous[0] = left; previous[1] = right;
            if (g_depth3d) printf("depth3d: maps latched=%u follow=%d\n", depth_applied, g_follow);
            { static unsigned b0, k0; unsigned b = g_warp_built[0] + g_warp_built[1], k = g_warp_kept[0] + g_warp_kept[1];
              if (b != b0 || k != k0) printf("warp: %u tables built, %u kept\n", b - b0, k - k0); b0 = b; k0 = k; }
            if (g_eoff_n)
                printf("eyesync: eye0->eye1 cb offset min/avg/max %lld/%lld/%lld us, shared %d own %d (window %lld us)\n",
                       (long long)g_eoff_min, (long long)(g_eoff_sum / g_eoff_n), (long long)g_eoff_max,
                       g_sync_shared, g_sync_own, (long long)g_eyesync_us);
            g_eoff_min = 1 << 30; g_eoff_max = 0; g_eoff_sum = 0; g_eoff_n = 0; g_sync_shared = 0; g_sync_own = 0;
            last = t;
            window = 0;
        }
    }
    printf("done: %d frames, %d get fails, %d proc errors\n", frames, fails, perr);
    /* leave the last frames held: GDC keeps showing the last picture */
    _exit(0);
}
