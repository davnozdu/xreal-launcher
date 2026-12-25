/* phost v2 - minimal plugin host for Pilot's libnr_perception.so (3DoF reuse).
 * Host interfaces are logging stubs except the few with known meaning:
 *   214cdf45.0(obj, ver, table72, 72)  register sub-plugin
 *   c6414659.0(ctx, desc56, 56, ...)   register pose provider (desc fn0 = GetDevicePose)
 *   a3434554.0(ctx, desc8, 8, ...)     subscribe IMU (desc fn0 = cb(ctx, 2, NRImuData*, 128)) */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define NIF 24
#define NFN 96
static const char *if_guid[NIF];
static long if_size[NIF];
static int nif;
static volatile int last_stub = -1;
static int stub_calls[NIF * NFN];
static int quiet;

typedef long (*fn_t)(long, long, long, long, long, long, long, long);
#define MAXP 16
static void *reg_obj[MAXP]; static fn_t reg_tbl[MAXP][9]; static int nreg;
static long ctx_of[MAXP];
static long pose_ctx[MAXP]; static fn_t pose_desc[MAXP][7]; static int npose;
static long imu_ctx[MAXP]; static fn_t imu_cb[MAXP]; static int nimu;
static int cur_plugin = -1;

static int is_str(long p, long n) {
    if (p < 0x10000 || n <= 0 || n > 200) return 0;
    const char *s = (const char *)p;
    for (long i = 0; i < n; i++) if (s[i] < 32 || s[i] > 126) return 0;
    return 1;
}

static long stub_common(int id, long a, long b, long c, long d, long e, long f, long g, long h) {
    (void)f; (void)g; (void)h;
    last_stub = id;
    const char *gid = if_guid[id / NFN] ? if_guid[id / NFN] : "?";
    int fn = id % NFN;
    int n = ++stub_calls[id];
    if (!strncmp(gid, "214cdf45", 8) && fn == 0 && nreg < MAXP) {
        reg_obj[nreg] = (void *)a; memcpy(reg_tbl[nreg], (void *)c, 72);
        printf("REGISTER sub-plugin #%d obj %lx ver \"%s\"\n", nreg, a, (char *)b);
        nreg++;
        return 0;
    }
    if (!strncmp(gid, "c6414659", 8) && fn == 0 && npose < MAXP) {
        pose_ctx[npose] = a; memcpy(pose_desc[npose], (void *)b, 56);
        printf("POSE provider ctx %lx (plugin %d)\n", a, cur_plugin); npose++; return 0;
    }
    if (!strncmp(gid, "a3434554", 8) && fn == 0 && nimu < MAXP) {
        imu_ctx[nimu] = a; imu_cb[nimu] = *(fn_t *)b;
        printf("IMU subscriber ctx %lx (plugin %d)\n", a, cur_plugin); nimu++; return 0;
    }
    long ret = 0;
    if (!strncmp(gid, "6cf29e17", 8) && (fn == 3 || fn == 5 || fn == 18)) {
        const char *f = fn == 3 ? "/usrdata/opt/phost/calib.json" : fn == 5 ? "/usrdata/opt/phost/user.json" : "/usrdata/opt/phost/device.json";
        FILE *fp = fopen(f, "rb"); char *buf = NULL; long n2 = 0;
        if (fp) { fseek(fp, 0, SEEK_END); n2 = ftell(fp); rewind(fp); buf = malloc(n2 + 1); n2 = fread(buf, 1, n2, fp); buf[n2] = 0; fclose(fp); }
        *(char **)b = buf; *(uint32_t *)c = (uint32_t)n2;
        printf("CONFIG %.8s.%d -> %s (%ld bytes)\n", gid, fn, f, n2);
        return buf ? 0 : 4;
    }
    /* GetDeviceType(ctx, int *out): without it the SLAM has no per-model settings. Trial host only. */
    if (!strncmp(gid, "6cf29e17", 8) && fn == 7 && getenv("DEVTYPE")) { *(int32_t *)b = atoi(getenv("DEVTYPE")); return 0; }
    if (!strncmp(gid, "6cf29e17", 8) && (fn == 2 || fn == 14 || fn == 17 || fn == 8)) ret = 4;
    if (getenv("RET")) { /* RET="6cf29e17.3=1,..." overrides */
        char key[32]; snprintf(key, sizeof key, "%.8s.%d=", gid, fn);
        const char *q = strstr(getenv("RET"), key); if (q) ret = strtol(q + strlen(key), NULL, 0);
    }
    if (!quiet && (n <= 3 || (n & (n - 1)) == 0)) {
        char ex[256] = "";
        if (is_str(b, c)) snprintf(ex, sizeof ex, " b=\"%.*s\"", (int)c, (char *)b);
        else if (is_str(c, d)) snprintf(ex, sizeof ex, " c=\"%.*s\"", (int)d, (char *)c);
        printf("STUB %.8s.%d #%d (%lx, %lx, %lx, %lx, %lx)%s -> %ld\n", gid, fn, n, a, b, c, d, e, ex, ret);
    }
    return ret;
}
#include "stubs.h"

static const struct { const char *g; long sz; } known[] = {
    {"6cf29e171b4e9cea03dc9924632be899", 208}, {"b54d0bbc510115ee56a068d12745fa98", 624},
    {"775c04afd63d0d9b672d030d543d7120", 120}, {"a29e2bb8758cd7d5bb23b7cd939547da", 72},
    {"0046ab065a4a1e23911f7c0cfeb89daa", 48},  {"214cdf453b0044d53744c847a0e338ac", 48},
    {"fe44404ca7b9c10cedf8650edb6d769c", 48},  {"1b4f1581a1517ad4cb6f5f29608f5286", 40},
    {"414b794fe45cb2326b655a3e4d4210ab", 32},  {"524640eaaabfbaf9e2dc775bfa447696", 32},
    {"a34345548ae931d7fdb81f30eb40e4ac", 24},  {"184f1157c7dc1baf5e4e7a7e96babda9", 16},
    {"c641465999ea271d9e6a224af5d3f189", 16},  {"6248e383b1f4403e73eb29364a145aab", 8},
};

static long host_getif(const uint8_t *guid, long *size_io) {
    char gs[33];
    for (int i = 0; i < 16; i++) sprintf(gs + i * 2, "%02x", guid[i]);
    for (int i = 0; i < nif; i++)
        if (!strcmp(if_guid[i], gs)) { if (size_io) *size_io = (*size_io > 0 && *size_io < if_size[i]) ? *size_io : if_size[i]; return (long)&g_stubs[i * NFN]; }
    for (size_t k = 0; k < sizeof known / sizeof known[0]; k++)
        if (!strcmp(known[k].g, gs) && nif < NIF) {
            int i = nif++;
            if_guid[i] = known[k].g; if_size[i] = known[k].sz;
            printf("GETIF %s -> if%d (asked %ld)\n", gs, i, size_io ? *size_io : -1);
            if (size_io) *size_io = (*size_io > 0 && *size_io < if_size[i]) ? *size_io : if_size[i];
            return (long)&g_stubs[i * NFN];
        }
    printf("GETIF %s -> NULL\n", gs);
    if (size_io) *size_io = 0;
    return 0;
}

static void on_fault(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_;
    void *pc = (void *)uc->uc_mcontext.pc, *lr = (void *)uc->uc_mcontext.regs[30];
    Dl_info a = {0}, b = {0};
    dladdr(pc, &a); dladdr(lr, &b);
    printf("FAULT sig %d addr %p pc %s+0x%lx lr %s+0x%lx last_stub %.8s.%d\n", sig, si->si_addr,
           a.dli_fname ? a.dli_fname : "?", (long)((char *)pc - (char *)a.dli_fbase),
           b.dli_fname ? b.dli_fname : "?", (long)((char *)lr - (char *)b.dli_fbase),
           last_stub >= 0 && if_guid[last_stub / NFN] ? if_guid[last_stub / NFN] : "?", last_stub % NFN);
    _exit(9);
}
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }

#include <pthread.h>
#include <fcntl.h>
#include <sys/mman.h>
#include "xreal_pose.h"
#include "head_lite.h"
#include "imu_ring.h"
static struct imu_ring *g_ring;
static volatile uint64_t g_last_mono;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_feed = -1;           /* index of the subscriber fed with IMU */
static volatile uint64_t g_live, g_last_t;
static volatile float g_dbg[7];

/* Accelerometer temple-tap detector (0% extra I/O, 0 mW), fed with every IMU sample
 * (ICM-45686, 800 Hz). There is ONE IMU in the glasses: the side comes from the sign of
 * the first X push (a tap on the right temple shoves the frame to -X).
 * All timing uses the IMU sample timestamp, not the callback arrival time: samples can
 * arrive in batches that share one arrival time. */
static volatile uint32_t g_tap_seq = 0, g_tap_count = 0, g_tap_side = 0;
static volatile float    g_tap_peak = 0.0f, g_tap_hx = 0.0f;
static volatile uint32_t g_hit_seq = 0, g_hit_side = 0;

static void tap_publish(int count, float peak_max, float hx_sum) {
    g_tap_count = (uint32_t)count;
    g_tap_side  = (hx_sum < 0.0f) ? (uint32_t)'R' : (uint32_t)'L';
    g_tap_peak  = peak_max;
    g_tap_hx    = hx_sum / (float)count;
    __sync_synchronize();
    g_tap_seq++; /* written last: readers retry if it changed while they copied */
}

static void tap_feed(float ax, float ay, float az, uint64_t mono_ns) {
    static int init = 0;
    static float lp[3];
    static uint64_t prev_ns = 0;
    static int count = 0;
    static uint64_t last_tap_ns = 0, last_end_ns = 0;
    static float peak_max = 0.0f, hx_sum = 0.0f;
    static int in_shock = 0;
    static uint64_t shock_start_ns = 0;
    static float shock_first_hx = 0.0f, shock_first_hy = 0.0f, shock_first_hz = 0.0f, shock_peak = 0.0f;

    if (!init || mono_ns <= prev_ns) {
        if (!init) { lp[0] = ax; lp[1] = ay; lp[2] = az; init = 1; }
        prev_ns = mono_ns;
        return;
    }
    /* Low-pass with a fixed ~16.7 ms time constant whatever the sample rate is */
    float dts = (float)(mono_ns - prev_ns) * 1e-9f;
    prev_ns = mono_ns;
    if (dts > 0.05f) dts = 0.05f;
    float k = 1.0f - expf(-dts / 0.0167f);
    lp[0] += (ax - lp[0]) * k;
    lp[1] += (ay - lp[1]) * k;
    lp[2] += (az - lp[2]) * k;

    float hx = ax - lp[0], hy = ay - lp[1], hz = az - lp[2];
    float mag = sqrtf(hx * hx + hy * hy + hz * hz);

    /* Emit completed 2x/3x/4x series after 520 ms of quiet */
    if (count > 0 && last_tap_ns > 0 && (mono_ns - last_tap_ns) > 520000000ull) {
        if (count >= 2 && count <= 4) tap_publish(count, peak_max, hx_sum);
        count = 0; peak_max = 0.0f; hx_sum = 0.0f;
    }

    const float TH_HI = 11.0f; /* ~1.12 g crisp temple tap (measured 12-29 m/s^2) */
    const float TH_LO = 3.5f;
    if (!in_shock) {
        /* Rebound guard: a new tap must start >= 100 ms after the previous one started AND
         * >= 25 ms after its shock died out, so the frame ringing after one hard tap does
         * not count as a second tap. */
        if (mag >= TH_HI && (last_tap_ns == 0 || ((mono_ns - last_tap_ns) >= 100000000ull &&
                                                  (mono_ns - last_end_ns) >= 25000000ull))) {
            in_shock = 1;
            shock_start_ns = mono_ns;
            shock_first_hx = hx; shock_first_hy = hy; shock_first_hz = hz;
            shock_peak = mag;
        }
    } else {
        if (mag > shock_peak) shock_peak = mag;
        if ((mono_ns - shock_start_ns) <= 4000000ull && fabsf(hx) > fabsf(shock_first_hx)) {
            shock_first_hx = hx; shock_first_hy = hy; shock_first_hz = hz;
        }
        uint64_t dur = mono_ns - shock_start_ns;
        if (mag < TH_LO || dur > 65000000ull) {
            in_shock = 0;
            last_end_ns = mono_ns;
            /* Reject long handling bumps (>55 ms) and non-horizontal shocks */
            if (dur <= 55000000ull && fabsf(shock_first_hx) >= 0.50f * shock_peak) {
                g_hit_side = (shock_first_hx < 0.0f) ? (uint32_t)'R' : (uint32_t)'L';
                __sync_synchronize();
                g_hit_seq++;
                if (count == 0 || (mono_ns - last_tap_ns) <= 550000000ull) {
                    count++;
                    if (shock_peak > peak_max) peak_max = shock_peak;
                    hx_sum += shock_first_hx;
                } else {
                    count = 1;
                    peak_max = shock_peak;
                    hx_sum = shock_first_hx;
                }
                last_tap_ns = shock_start_ns;
                if (count == 4) {
                    tap_publish(4, peak_max, hx_sum);
                    count = 0; peak_max = 0.0f; hx_sum = 0.0f;
                }
            }
        }
    }
}

/* TAPONLY=1 (dpgdc sets it while only the launcher menu is on screen): no 3DoF at all.
 * libnr_perception is not loaded, IMU samples go only to the temple-tap detector and the
 * shm carries taps + the packet counter (valid=0, so nobody takes the quaternion). That
 * drops the EKF at 1 kHz, its tracking thread and the 1 kHz pose queries. */
static int g_taponly;
/* The vendor EKF drives the screen by default.
 * touch /usrdata/opt/var/pose-lite   = light 3DoF: head_lite.h instead, no libnr_perception, no tracking
 * thread and no pose thread; the IMU callback itself writes the shm.
 * touch /usrdata/opt/var/pose-shadow = the EKF drives the screen, the light one runs beside
 *                                      it and the difference goes to /tmp/pose-shadow.log */
static int g_lite, g_shadow;
static struct head_lite g_hl;
static struct xreal_pose_shm *g_lite_shm;
static double g_lite_pred_s;
static void live_one(const uint8_t *p) {
    if (p[0] != 2) return;
    uint32_t mask; memcpy(&mask, p + 0x15, 4);
    if (!(mask & 3)) return;
    uint64_t t; memcpy(&t, p + 5, 8);
    if (t <= g_last_t) return;
    g_last_t = t; g_last_mono = now_ns();
    int32_t r[7]; memcpy(r, p + 0x19, 24); memcpy(&r[6], p + 0x3d, 4);
    uint8_t pkt[128]; memset(pkt, 0, sizeof pkt);
    uint64_t cnt = g_live;
    memcpy(pkt, &t, 8); memcpy(pkt + 8, &t, 8); memcpy(pkt + 0x10, &cnt, 8);
    uint32_t m2 = 0x0b; memcpy(pkt + 0x18, &m2, 4);
    float v[10];
    for (int i = 0; i < 3; i++) v[i] = (float)(r[i] * (4000.0 / 8388608.0) * M_PI / 180.0);
    for (int i = 0; i < 3; i++) v[3 + i] = (float)(r[3 + i] * (32.0 / 8388608.0) * 9.80665);
    { /* raw ICM frame -> Pilot NRImuData frame: AXES="sx ix sy iy sz iz" (default -x, z, y) */
        static int ax[6] = {-1, 0, 1, 2, 1, 1}, init;
        if (!init) { init = 1; if (getenv("AXES")) sscanf(getenv("AXES"), "%d %d %d %d %d %d", &ax[0], &ax[1], &ax[2], &ax[3], &ax[4], &ax[5]); }
        float g[3] = {v[0], v[1], v[2]}, a[3] = {v[3], v[4], v[5]};
        for (int i = 0; i < 3; i++) { v[i] = ax[2 * i] * g[ax[2 * i + 1]]; v[3 + i] = ax[2 * i] * a[ax[2 * i + 1]]; }
    }
    v[6] = v[7] = v[8] = -3200; v[9] = (float)((int16_t)r[6] / 128.0 + 25.0);
    memcpy(pkt + 0x1c, v, sizeof v);
    if (g_ring) imu_ring_put(g_ring, pkt);
    for (int i = 0; i < 6; i++) g_dbg[i] = v[i]; g_dbg[6] = v[9];
    tap_feed(v[3], v[4], v[5], t); /* IMU sample time (ns), not batch arrival time */
    if (g_lite || g_shadow) {
        if (g_shadow) pthread_mutex_lock(&g_mu);
        head_lite_feed(&g_hl, v, v + 3, t);
        if (g_shadow) pthread_mutex_unlock(&g_mu);
    }
    if (!g_taponly && !g_lite) {
        pthread_mutex_lock(&g_mu);
        imu_cb[g_feed](imu_ctx[g_feed], 2, (long)pkt, 0x80, 0, 0, 0, 0);
        pthread_mutex_unlock(&g_mu);
    }
    g_live++;
}
static void copy_taps(struct xreal_pose_shm *sh) {
    uint32_t ts1, ts2, tc, tsd; float tp, th; int tt = 0;
    do {
        ts1 = g_tap_seq; __sync_synchronize();
        tc = g_tap_count; tsd = g_tap_side; tp = g_tap_peak; th = g_tap_hx;
        __sync_synchronize(); ts2 = g_tap_seq;
    } while (ts1 != ts2 && ++tt < 4);
    if (ts1 == ts2) {
        sh->tap_count = tc; sh->tap_side = tsd;
        sh->tap_peak = tp; sh->tap_hx = th; sh->tap_seq = ts2;
    }
    sh->hit_side = g_hit_side; sh->hit_seq = g_hit_seq;
}
/* Once per delivered batch, on the IMU thread: the newest pose, `pred` ahead. */
static void lite_publish(void) {
    struct xreal_pose_shm *sh = g_lite_shm;
    if (!sh || !g_hl.started) return;
    float q[4];
    head_lite_pose(&g_hl, (float)g_lite_pred_s, q);
    sh->seq++; __sync_synchronize();
    memcpy((void *)sh->q, q, 16); memset((void *)sh->pos, 0, 12);
    sh->t_ns = g_last_t + (uint64_t)(g_lite_pred_s * 1e9); sh->mono_ns = now_ns();
    sh->packets = g_live; sh->valid = 1;
    copy_taps(sh);
    __sync_synchronize(); sh->seq++;
}
static volatile int g_batch_len;
static void live_cb(const uint8_t *buf, int len) {
    if (!g_batch_len) g_batch_len = len;
    if (len >= 0x34 + 128) { int n = (len - 0x34) / 128; for (int i = 0; i < n; i++) live_one(buf + 0x34 + i * 128); }
    else if (len >= 128) live_one(buf);
    if (g_lite) lite_publish();
}
/* EKF against the light one: turn over 48 ms (what the eye sees), over 1 s, and tilt. */
static void shadow_compare(const float *e, float ahead) {
    static float he[21][4], hl[21][4]; static int k; static uint64_t next; static FILE *fo;
    static double s48, m48, s1, m1, mt; static int n;
    if (!fo) { fo = fopen("/tmp/pose-shadow.log", "w"); if (!fo) return; }
    if (now_ns() < next) return;
    next = now_ns() + 48000000ull;
    int i = k % 21; k++;
    memcpy(he[i], e, 16); head_lite_pose(&g_hl, ahead, hl[i]);
    if (k <= 21) return;
    for (int w = 0; w < 2; w++) {
        int j = (i + 21 - (w ? 20 : 1)) % 21; float r[2][4];
        for (int c = 0; c < 2; c++) {
            const float *a = c ? hl[j] : he[j], *b = c ? hl[i] : he[i];
            r[c][0] = a[3]*b[0] - a[0]*b[3] - a[1]*b[2] + a[2]*b[1];
            r[c][1] = a[3]*b[1] + a[0]*b[2] - a[1]*b[3] - a[2]*b[0];
            r[c][2] = a[3]*b[2] - a[0]*b[1] + a[1]*b[0] - a[2]*b[3];
            r[c][3] = a[3]*b[3] + a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
        }
        float d = fabsf(r[0][0]*r[1][0] + r[0][1]*r[1][1] + r[0][2]*r[1][2] + r[0][3]*r[1][3]);
        double g = 2 * acos(d > 1 ? 1 : d) * 57.29578;
        if (w) { s1 += g; if (g > m1) m1 = g; } else { s48 += g; if (g > m48) m48 = g; }
    }
    float u[2][3];
    for (int c = 0; c < 2; c++) {
        const float *q = c ? hl[i] : he[i];
        u[c][0] = 2*(q[0]*q[1] + q[3]*q[2]); u[c][1] = 1 - 2*(q[0]*q[0] + q[2]*q[2]); u[c][2] = 2*(q[1]*q[2] - q[3]*q[0]);
    }
    float d = u[0][0]*u[1][0] + u[0][1]*u[1][1] + u[0][2]*u[1][2];
    double tilt = acos(d > 1 ? 1 : d) * 57.29578; if (tilt > mt) mt = tilt;
    if (++n == 42) {
        fprintf(fo, "48ms mean %.3f max %.3f | 1s mean %.3f max %.3f | tilt max %.2f deg | zero %.4f %.4f %.4f rests %d\n",
                s48/n, m48, s1/n, m1, mt, g_hl.b[0], g_hl.b[1], g_hl.b[2], g_hl.rests);
        fflush(fo); n = 0; s48 = m48 = s1 = m1 = mt = 0;
    }
}
static void *g_reg[32];
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    struct sigaction sa = {0};
    sa.sa_sigaction = on_fault; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGABRT, &sa, NULL);
    const char *lib = "/usrdata/pilot/bin/libnr_perception.so";
    if (getenv("LIVE")) g_ring = imu_ring_map(1);
    int secs = argc > 1 ? atoi(argv[1]) : 5;
    const char *only = argc > 2 ? argv[2] : NULL;   /* start only plugins whose index list contains this */
    if (getenv("TAPONLY") && getenv("LIVE") && getenv("POSED")) {
        g_taponly = 1;
        void *li = dlopen("/lib/libimu.so", RTLD_NOW);
        if (!li) { printf("libimu: %s\n", dlerror()); return 3; }
        int (*setcb)(void (*)(const uint8_t *, int)) = dlsym(li, "NRImuSetCallback");
        int (*start)(void) = dlsym(li, "NRImuStart");
        int cbr = setcb(live_cb);
        int st = start();
        printf("tap-only: NRImuSetCallback %d NRImuStart %d\n", cbr, st);
        int fd = open("/dev/shm/xreal_pose", O_RDWR | O_CREAT, 0666);
        if (fd < 0 || ftruncate(fd, 4096)) { perror("shm"); return 4; }
        struct xreal_pose_shm *sh = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (sh == MAP_FAILED) { perror("mmap"); return 4; }
        g_tap_seq += sh->tap_seq;   /* readers keep their last seq across phost restarts */
        g_hit_seq += sh->hit_seq;
        uint64_t t0 = now_ns();
        while (secs <= 0 || now_ns() - t0 < (uint64_t)secs * 1000000000ull) {
            usleep(20000);   /* 50 Hz: a gesture is published >= 520 ms after its last tap */
            uint32_t ts1, ts2, tc, tsd; float tp, th; int tt = 0;
            do {
                ts1 = g_tap_seq; __sync_synchronize();
                tc = g_tap_count; tsd = g_tap_side; tp = g_tap_peak; th = g_tap_hx;
                __sync_synchronize(); ts2 = g_tap_seq;
            } while (ts1 != ts2 && ++tt < 4);
            sh->seq++; __sync_synchronize();
            sh->valid = 0; sh->mono_ns = now_ns(); sh->packets = g_live;
            if (ts1 == ts2) {
                sh->tap_count = tc; sh->tap_side = tsd;
                sh->tap_peak = tp; sh->tap_hx = th; sh->tap_seq = ts2;
            }
            sh->hit_side = g_hit_side; sh->hit_seq = g_hit_seq;
            __sync_synchronize(); sh->seq++;
        }
        _exit(0);
    }
    if (getenv("LIVE") && getenv("POSED")) {
        g_shadow = access("/usrdata/opt/var/pose-shadow", F_OK) == 0;
        g_lite = !g_shadow && access("/usrdata/opt/var/pose-lite", F_OK) == 0;
    }
    if (g_lite || g_shadow) {
        static char js[262144];
        FILE *cf = fopen("/usrdata/opt/phost/calib.json", "r");
        if (cf) { js[fread(js, 1, sizeof js - 1, cf)] = 0; fclose(cf); head_lite_factory_zero(&g_hl, js); }
        printf("light 3DoF: factory zero %.4f %.4f %.4f rad/s\n", g_hl.b[0], g_hl.b[1], g_hl.b[2]);
    }
    if (g_lite) {
        void *li = dlopen("/lib/libimu.so", RTLD_NOW);
        if (!li) { printf("libimu: %s\n", dlerror()); return 3; }
        int (*setcb)(void (*)(const uint8_t *, int)) = dlsym(li, "NRImuSetCallback");
        int (*start)(void) = dlsym(li, "NRImuStart");
        if (!setcb || !start) { printf("libimu: symbols missing\n"); return 3; }
        int fd = open("/dev/shm/xreal_pose", O_RDWR | O_CREAT, 0666);
        if (fd < 0 || ftruncate(fd, 4096)) { perror("shm"); return 4; }
        struct xreal_pose_shm *sh = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (sh == MAP_FAILED) { perror("mmap"); return 4; }
        g_tap_seq += sh->tap_seq;   /* readers keep their last seq across phost restarts */
        g_hit_seq += sh->hit_seq;
        if (sh->seq & 1) sh->seq++; /* the previous phost was killed inside a write */
        g_lite_pred_s = getenv("PRED_MS") ? atof(getenv("PRED_MS")) * 1e-3 : 0;
        g_lite_shm = sh;
        int cbr = setcb(live_cb), st = start();
        printf("light 3DoF: NRImuSetCallback %d NRImuStart %d prediction %.0f ms\n", cbr, st, g_lite_pred_s * 1e3);
        for (int i = 0; secs <= 0 || i < secs; i++) {
            sleep(1);
            if (i == 10 || i % 300 == 299)
                printf("light 3DoF: %llu samples, zero %.4f %.4f %.4f rad/s from %d rests\n",
                       (unsigned long long)g_live, g_hl.b[0], g_hl.b[1], g_hl.b[2], g_hl.rests);
        }
        _exit(0);
    }
    void *h = dlopen(lib, RTLD_NOW | RTLD_GLOBAL);
    if (!h) { printf("dlopen: %s\n", dlerror()); return 2; }
    long (*load)(void *) = dlsym(h, "NRPluginLoad");
    g_reg[0] = (void *)host_getif;
    g_reg[3] = (void *)1; g_reg[7] = (void *)0x81;
    load(g_reg);
    printf("NRPluginLoad done, %d sub-plugins\n", nreg);
    for (int i = 0; i < nreg; i++) {
        ctx_of[i] = (long)calloc(1, 0x1000);
        cur_plugin = i;
        printf("== fn0(ctx %lx) plugin %d\n", ctx_of[i], i);
        long rc = reg_tbl[i][0](ctx_of[i], 0, 0, 0, 0, 0, 0, 0);
        printf("   fn0 -> %ld\n", rc);
    }
    for (int i = 0; i < nreg; i++) {
        char k[8]; snprintf(k, sizeof k, "%d", i);
        if (only && !strstr(only, k)) continue;
        cur_plugin = i;
        printf("== fn1/fn2(ctx %lx) plugin %d\n", ctx_of[i], i);
        long r1 = reg_tbl[i][1](ctx_of[i], 0, 2, 1, 0, 0, 0, 0);
        long r2 = reg_tbl[i][2](ctx_of[i], 0, 2, 1, 0, 0, 0, 0);
        printf("   fn1 -> %ld fn2 -> %ld\n", r1, r2);
    }
    quiet = 1;
    if (getenv("LIVE")) {
        g_feed = only ? atoi(only) : 1;
        void *li = dlopen("/lib/libimu.so", RTLD_NOW);
        if (!li) { printf("libimu: %s\n", dlerror()); return 3; }
        int (*setcb)(void (*)(const uint8_t *, int)) = dlsym(li, "NRImuSetCallback");
        int (*setcb_eis)(void (*)(const uint8_t *, int)) = dlsym(li, "NRImuSetCallback_EIS");
        int (*start)(void) = dlsym(li, "NRImuStart");
        (void)setcb_eis;
        int cbr = setcb(live_cb);
        int st = start();
        printf("NRImuSetCallback %d NRImuStart %d\n", cbr, st);
        uint64_t t0 = now_ns();
        if (getenv("POSED")) { /* pose daemon: 1 kHz into /dev/shm/xreal_pose */
            int fd = open("/dev/shm/xreal_pose", O_RDWR | O_CREAT, 0666);
            if (fd < 0 || ftruncate(fd, 4096)) { perror("shm"); return 4; }
            struct xreal_pose_shm *sh = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (sh == MAP_FAILED) { perror("mmap"); return 4; }
            g_tap_seq += sh->tap_seq;   /* readers keep their last seq across phost restarts */
            g_hit_seq += sh->hit_seq;
            int64_t pred = (int64_t)(getenv("PRED_MS") ? atof(getenv("PRED_MS")) * 1e6 : 0);
            printf("pose daemon: shm ok, prediction %lld ns\n", (long long)pred);
            while (secs <= 0 || now_ns() - t0 < (uint64_t)secs * 1000000000ull) {
                usleep(1000);
                if (!g_last_t) continue;
                uint64_t tq = g_last_t + (now_ns() - g_last_mono) + pred;
                float out[64]; memset(out, 0, sizeof out);
                pthread_mutex_lock(&g_mu);
                long rc = pose_desc[g_feed][0](pose_ctx[g_feed], (long)out, (long)tq, 1, 0, 0, 0, 0);
                if (g_shadow && !rc) shadow_compare(out + 3, (float)((now_ns() - g_last_mono + pred) * 1e-9));
                pthread_mutex_unlock(&g_mu);
                if (rc != 0) continue;
                sh->seq++; __sync_synchronize();
                memcpy((void *)sh->q, out + 3, 16); memcpy((void *)sh->pos, out, 12);
                sh->t_ns = tq; sh->mono_ns = now_ns(); sh->packets = g_live; sh->valid = 1;
                { /* consistent snapshot of the last gesture (IMU thread may publish meanwhile) */
                    uint32_t ts1, ts2, tc, tsd; float tp, th; int tt = 0;
                    do {
                        ts1 = g_tap_seq; __sync_synchronize();
                        tc = g_tap_count; tsd = g_tap_side; tp = g_tap_peak; th = g_tap_hx;
                        __sync_synchronize(); ts2 = g_tap_seq;
                    } while (ts1 != ts2 && ++tt < 4);
                    if (ts1 == ts2) {
                        sh->tap_count = tc; sh->tap_side = tsd;
                        sh->tap_peak = tp; sh->tap_hx = th; sh->tap_seq = ts2; /* inside sh->seq odd window */
                    }
                    sh->hit_side = g_hit_side; sh->hit_seq = g_hit_seq;
                }
                __sync_synchronize(); sh->seq++;
            }
            _exit(0);
        }
        while (now_ns() - t0 < (uint64_t)secs * 1000000000ull) {
            usleep(250000);
            float out[64]; memset(out, 0, sizeof out);
            pthread_mutex_lock(&g_mu);
            long rc = pose_desc[g_feed][0](pose_ctx[g_feed], (long)out, (long)g_last_t, 1, 0, 0, 0, 0);
            pthread_mutex_unlock(&g_mu);
            double x = out[3], y = out[4], z = out[5], w = out[6];
            double yaw = atan2(2 * (w * y + x * z), 1 - 2 * (x * x + y * y)) * 180 / M_PI;
            double pit = asin(fmax(-1, fmin(1, 2 * (w * x - y * z)))) * 180 / M_PI;
            double rol = atan2(2 * (w * z + x * y), 1 - 2 * (x * x + z * z)) * 180 / M_PI;
            printf("blen %d pkts %llu rc %ld q %.4f %.4f %.4f %.4f  euler(yxz) %.1f %.1f %.1f | gyro %.3f %.3f %.3f acc %.2f %.2f %.2f T %.1f\n",
                   g_batch_len, (unsigned long long)g_live, rc, x, y, z, w, yaw, pit, rol,
                   g_dbg[0], g_dbg[1], g_dbg[2], g_dbg[3], g_dbg[4], g_dbg[5], g_dbg[6]);
        }
        _exit(0);
    }
    /* stationary IMU: gravity on +Y (as in Pilot's live data: acc ~ (1.07, 9.18, -3.28)) */
    uint8_t pkt[128];
    uint64_t t0 = now_ns(), cnt = 0, next_pose = t0;
    while (now_ns() - t0 < (uint64_t)secs * 1000000000ull) {
        uint64_t t = now_ns();
        memset(pkt, 0, sizeof pkt);
        memcpy(pkt, &t, 8); memcpy(pkt + 8, &t, 8); memcpy(pkt + 0x10, &cnt, 8);
        uint32_t mask = 0x0b; memcpy(pkt + 0x18, &mask, 4);
        float v[10] = {0, 0, 0, 1.07f, 9.18f, -3.28f, -3200, -3200, -3200, 40.0f};
        if (getenv("GYRO") && t - t0 > 1000000000ull && t - t0 < 2000000000ull) sscanf(getenv("GYRO"), "%f %f %f", &v[0], &v[1], &v[2]);
        memcpy(pkt + 0x1c, v, sizeof v);
        for (int i = 0; i < nimu; i++) imu_cb[i](imu_ctx[i], 2, (long)pkt, 0x80, 0, 0, 0, 0);
        cnt++;
        if (t >= next_pose) {
            next_pose = t + 250000000ull;
            for (int i = getenv("POSEI") ? atoi(getenv("POSEI")) : 0; i < (getenv("ALLPOSE") ? npose : (getenv("POSEI") ? atoi(getenv("POSEI")) + 1 : 1)); i++) {
                float out[64]; memset(out, 0, sizeof out);
                long rc = pose_desc[i][0](pose_ctx[i], (long)out, (long)t, 1, 0, 0, 0, 0);
                printf("pose ctx %lx rc %ld pos %.3f %.3f %.3f quat %.4f %.4f %.4f %.4f\n", pose_ctx[i], rc,
                       out[0], out[1], out[2], out[3], out[4], out[5], out[6]);
            }
        }
        usleep(1000);
    }
    printf("done: imu packets %llu\n", (unsigned long long)cnt);
    return 0;
}
