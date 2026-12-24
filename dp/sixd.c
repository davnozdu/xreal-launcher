/* sixdof - trial of the stock 6dof_lite / 3dof_opti trackers beside the running phost.
 * Reads IMU from /dev/shm/xreal_imu, opens the gray camera itself, prints the pose.
 * Never writes /dev/shm/xreal_pose.   sixdof <secs> <plugin 1|4|8|c> [gray_res] */
#define main phost_main
#include "phost.c"
#undef main
#include <sys/resource.h>
#include <sys/prctl.h>
#include "dp_pos.h"
#include "gray_lux.h"
static int (*gc_create)(void), (*gc_release)(void), (*gc_start)(void), (*gc_stop)(void);
static int (*gc_setcb)(void *), (*gc_setres)(int), (*gc_setfmt)(int), (*gc_relframe)(uint64_t);
static volatile int cam_on, cam_frames, cam_opened; static volatile uint64_t cam_t, cam_mono;
static volatile int cam_mean, cam_det;
static struct gray_lux *glux;
static int cam_plugin = -1;
static void cam_cb(void *frame, uint32_t size, uint64_t block, uint64_t handle) {
    (void)size; (void)block;
    if (cam_on && frame) {
        uint8_t *f = frame; uint64_t t; memcpy(&t, f + 0x11, 8);
        if (!cam_frames) { uint32_t w[3], e[2]; memcpy(w, f + 5, 12); memcpy(e, f + 0x19, 8);
            printf("camera: first frame %ux%u stride %u id %d planes %u exposure %u readout %u size %u\n", w[0], w[1], w[2], (int8_t)f[4], f[0x10c], e[0], e[1], size); }
        if (cam_frames % 5 == 0) {      /* is there anything to see: brightness and fine detail */
            uint32_t w[3]; uint8_t *px; memcpy(w, f + 5, 12); memcpy(&px, f + 0x100, 8);
            uint8_t row[2048]; long sum = 0, det = 0, n = 0;
            if (px && w[0] <= sizeof row) for (uint32_t y = 4; y < w[1]; y += 16) {
                memcpy(row, px + (size_t)y * w[2], w[0]);
                for (uint32_t x = 8; x + 8 < w[0]; x += 4) { int l = row[x-4]+row[x-3]+row[x-2]+row[x-1], r = row[x]+row[x+1]+row[x+2]+row[x+3]; sum += row[x]; det += abs(l - r) > 32; n++; }
            }
            if (n && glux) {
                uint32_t e, g; memcpy(&e, f + 0x19, 4); memcpy(&g, f + 0x21, 4);
                static struct gray_state gs; double l = gray_lux_step(&gs, (double)sum / n, e * 1e-6, g / 256.0);
                if (cam_frames >= 5) { glux->lux = (float)l; glux->mean = (float)sum / n; glux->exp_ms = e * 1e-6f; glux->gain = g / 256.0f; __sync_synchronize(); glux->mono_ns = now_ns(); }
            }
            if (n && cam_frames % 15 == 0) { cam_mean = (int)(sum / n); cam_det = (int)(det * 1000 / n); }
        }
        cam_t = t; cam_mono = now_ns(); cam_frames++;
        if (cam_plugin >= 0) imu_cb[cam_plugin](imu_ctx[cam_plugin], 1, (long)frame, 0x140, 0, 0, 0, 0);
    }
    gc_relframe(handle);
}
static int cam_open(int res) {
    void *l = dlopen("/lib/libgrayscale_camera.so", RTLD_NOW | RTLD_GLOBAL);
    if (!l) { printf("camera: %s\n", dlerror()); return 0; }
#define S(v, n) if (!(v = dlsym(l, "NRGrayscaleCamera" n))) { printf("camera: no " n "\n"); return 0; }
    S(gc_create, "Create") S(gc_release, "Release") S(gc_setcb, "InitSetCallback") S(gc_setres, "InitSetImageResolution")
    S(gc_setfmt, "InitSetPixelFormat") S(gc_start, "Start") S(gc_stop, "Stop") S(gc_relframe, "ReleaseFrame")
    int rc = gc_create(); printf("camera: create %d\n", rc); if (rc) return 0;
    gc_setcb((void *)cam_cb); int a = gc_setfmt(2), b = gc_setres(res);
    cam_on = 1; cam_opened = 1; rc = gc_start(); printf("camera: format %d res %d start %d\n", a, b, rc);
    if (rc) { cam_on = 0; cam_opened = 0; gc_release(); return 0; }
    return 1;
}
/* a client killed with the camera open stays in media_service until reboot */
static void cam_close(void) { if (!cam_opened) return; cam_opened = 0; cam_on = 0; int a = gc_stop(), b = gc_release(); printf("camera: stop %d release %d\n", a, b); }
static volatile sig_atomic_t run6 = 1;
static void on_term(int s) { (void)s; run6 = 0; }
static void on_crash(int sig, siginfo_t *si, void *uc) { static int once; if (!once++) { alarm(5); cam_close(); } on_fault(sig, si, uc); }
/* the map grows all the time and the glasses have 244 MB in all */
static long mem_free_kb(void) {
    FILE *f = fopen("/proc/meminfo", "r"); char l[96]; long v, sum = 0; if (!f) return -1;
    while (fgets(l, sizeof l, f)) if (sscanf(l, "MemFree: %ld", &v) == 1 || sscanf(l, "Cached: %ld", &v) == 1) sum += v;
    fclose(f); return sum;
}
static long rss_kb(void) { FILE *f = fopen("/proc/self/statm", "r"); long a = 0, b = 0; if (f) { if (fscanf(f, "%ld %ld", &a, &b) != 2) b = 0; fclose(f); } return b * 4; }
static volatile uint64_t fed, lost; static struct imu_ring *rd;
static void *imu_thread(void *arg) {
    int p = (int)(long)arg; uint64_t n = rd->head; uint8_t pkt[128];
    while (run6) {
        int r = imu_ring_get(rd, n, pkt);
        if (r == 0) { usleep(2000); continue; }
        if (r < 0) { uint64_t h = rd->head; lost += h - n; n = h; continue; }
        n++;
        uint64_t t; memcpy(&t, pkt, 8); if (t <= g_last_t) continue;
        g_last_t = t; g_last_mono = now_ns();
        imu_cb[p](imu_ctx[p], 2, (long)pkt, 0x80, 0, 0, 0, 0); fed++;
    }
    return 0;
}
/* sixd: 6dof_lite as a service for dpgdc. Publishes the head position only.
 * Exit codes: 3 no IMU ring, 4 no camera, 5 tracker flew away, 6 camera taken by htd, 7 memory. */
#define HTD_PID "/usrdata/opt/var/htd.pid"
static int htd_claim(void) {    /* xreal_als leaves the camera alone while this pid is a "htd_host" */
    int pid = 0; char p[64], c[32] = ""; FILE *f = fopen(HTD_PID, "r");
    if (f) { if (fscanf(f, "%d", &pid) != 1) pid = 0; fclose(f); }
    if (pid > 1 && pid != getpid()) {
        snprintf(p, sizeof p, "/proc/%d/comm", pid);
        if ((f = fopen(p, "r"))) { if (!fgets(c, sizeof c, f)) c[0] = 0; fclose(f); }
        if (!strncmp(c, "htd_host", 8)) return 0;
    }
    prctl(PR_SET_NAME, "htd_host");
    if (!(f = fopen(HTD_PID, "w"))) return 0;
    fprintf(f, "%d\n", getpid()); fclose(f);
    return 1;
}
static int sixd_loop(const struct xreal_pose_shm *sh) {
    int fd = open("/dev/shm/xreal_pos", O_RDWR | O_CREAT, 0666);
    if (fd < 0 || ftruncate(fd, 4096)) return 1;
    struct xreal_pos_shm *o = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); close(fd);
    if (o == MAP_FAILED) return 1;
    if (o->seq & 1) o->seq++;
    uint32_t epoch = o->epoch + 1; struct pos_track tr = {0};
    uint64_t start = now_ns(), prev = 0, seen = start, note = 0; int rc = 0, ok = 0;
    float good[3] = {0};
    for (unsigned k = 0; run6; k++) {
        usleep(8000);
        uint64_t n = now_ns(); float v[64]; memset(v, 0, sizeof v);
        if ((k & 63) == 0) {
            long fr = mem_free_kb(), rs = rss_kb();
            if ((fr >= 0 && fr < 60000) || rs > 90000) { printf("sixd: memory free %ld own %ld kB\n", fr, rs); rc = 7; break; }
        }
        if (n - start < 1500000000ull) continue;            /* the tracker finds its feet */
        float qh[4]; uint32_t a, b; int t = 0;
        do { a = sh->seq; __sync_synchronize(); for (int i = 0; i < 4; i++) qh[i] = sh->q[i]; __sync_synchronize(); b = sh->seq; } while ((a != b || (a & 1)) && ++t < 8);
        int r = t < 8 && sh->valid && g_last_t ? (int)pose_desc[4][0](pose_ctx[4], (long)v, (long)g_last_t, 1, 0, 0, 0, 0) : -1;
        if (r == 0) {
            if (pos_track_step(&tr, v, v + 3, qh, prev ? (double)(n - prev) * 1e-9 : 0.008)) { printf("sixd: position lost at %.2f %.2f %.2f\n", v[0], v[1], v[2]); rc = 5; break; }
            prev = n;
        }
        /* a bare ceiling has nothing to hold on to: stop trusting it before it runs away */
        if (cam_mono && n - cam_mono < 300000000ull && cam_det >= 35 && r == 0) seen = n;
        int now_ok = n - seen < 400000000ull;
        if (now_ok && !ok) epoch++;                         /* whatever it did meanwhile does not count */
        ok = now_ok;
        if (ok) for (int i = 0; i < 3; i++) good[i] = (float)tr.p[i];
        o->seq++; __sync_synchronize();
        o->valid = ok; o->epoch = epoch; o->mono_ns = n; for (int i = 0; i < 3; i++) o->p[i] = good[i];
        __sync_synchronize(); o->seq++;
        if (n - note > 5000000000ull) { note = n; printf("sixd: ok %d p %.3f %.3f %.3f cam %d light %d detail %d lux %.2f rss %ld lost %llu\n", ok, good[0], good[1], good[2], cam_frames, cam_mean, cam_det, glux ? glux->lux : 0.0, rss_kb(), (unsigned long long)lost); }
    }
    o->seq++; __sync_synchronize(); o->valid = 0; __sync_synchronize(); o->seq++;
    return rc;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 3) return 1;
    int secs = atoi(argv[1]), daemon6 = argv[2][0] == 'd', cam_only = argv[2][0] == 'c', p = daemon6 ? 4 : cam_only ? -1 : atoi(argv[2]), res = argc > 3 ? atoi(argv[3]) : 3;
    struct sigaction sa = {0}; sa.sa_sigaction = on_crash; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0); sigaction(SIGILL, &sa, 0); sigaction(SIGABRT, &sa, 0);
    signal(SIGTERM, on_term); signal(SIGINT, on_term); signal(SIGHUP, on_term);
    setpriority(PRIO_PROCESS, 0, 5);            /* the display goes first */
    int fd = open("/dev/shm/xreal_pose", O_RDONLY);
    const struct xreal_pose_shm *sh = fd < 0 ? 0 : mmap(0, 4096, PROT_READ, MAP_SHARED, fd, 0);
    if (sh == MAP_FAILED) sh = 0;
    if (daemon6) {
        setenv("DEVTYPE", "1004", 0);     /* loads "single camera low performance config" */
        if (!sh) return 3;
        if (!htd_claim()) { printf("sixd: camera is used by htd\n"); return 6; }
        int gfd = open("/dev/shm/xreal_graylux", O_RDWR | O_CREAT, 0644);
        if (gfd >= 0 && !ftruncate(gfd, 4096)) {
            void *gm = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, gfd, 0);
            if (gm != MAP_FAILED) { glux = gm; glux->mono_ns = 0; glux->magic = GRAY_LUX_MAGIC; }
        }
        if (gfd >= 0) close(gfd);
    }
    if (!cam_only) {
        rd = imu_ring_map(0); uint64_t h0 = rd ? rd->head : 0; usleep(100000);
        if (!rd || rd->head == h0) { printf("no IMU ring data\n"); return 3; }
        void *h = dlopen("/usrdata/pilot/bin/libnr_perception.so", RTLD_NOW | RTLD_GLOBAL);
        if (!h) { printf("%s\n", dlerror()); return 2; }
        quiet = 1;
        g_reg[0] = (void *)host_getif; g_reg[3] = (void *)1; g_reg[7] = (void *)0x81;
        ((long (*)(void *))dlsym(h, "NRPluginLoad"))(g_reg);
        for (int i = 0; i < nreg; i++) { ctx_of[i] = (long)calloc(1, 0x1000); cur_plugin = i; reg_tbl[i][0](ctx_of[i], 0, 0, 0, 0, 0, 0, 0); }
        if (p >= nreg || p >= nimu || p >= npose || imu_ctx[p] != ctx_of[p] || pose_ctx[p] != ctx_of[p]) { printf("bad plugin %d\n", p); return 2; }
        cur_plugin = p; quiet = 0;
        long r1 = reg_tbl[p][1](ctx_of[p], 0, 2, 1, 0, 0, 0, 0), r2 = reg_tbl[p][2](ctx_of[p], 0, 2, 1, 0, 0, 0, 0);
        printf("plugin %d init %ld start %ld\n", p, r1, r2);
        pthread_t th; pthread_create(&th, 0, imu_thread, (void *)(long)p);
        if (p == 4) cam_plugin = p;
    }
    if (run6 && (cam_only || p == 4) && !cam_open(res)) { run6 = 0; }
    if (daemon6) {
        int rc = run6 ? sixd_loop(sh) : cam_frames ? 0 : 4;
        run6 = 0; cam_close(); unlink(HTD_PID); usleep(50000); printf("sixd: exit %d\n", rc); _exit(rc);
    }
    uint64_t t0 = now_ns(), cpu0 = 0; int f0 = 0;
    for (int k = 0; run6 && now_ns() - t0 < (uint64_t)secs * 1000000000ull; k++) {
        usleep(100000);
        long fr = mem_free_kb(), rs = rss_kb();
        if ((fr >= 0 && fr < 70000) || rs > 120000) { printf("STOP memory: free+cached %ld kB, own %ld kB\n", fr, rs); break; }
        float o[64]; memset(o, 0, sizeof o); long rc = -1;
        if (p >= 0 && g_last_t) rc = pose_desc[p][0](pose_ctx[p], (long)o, (long)g_last_t, 1, 0, 0, 0, 0);
        struct rusage u; getrusage(RUSAGE_SELF, &u);
        uint64_t cpu = (uint64_t)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000000 + u.ru_utime.tv_usec + u.ru_stime.tv_usec;
        uint64_t it = p >= 0 ? g_last_t : sh ? sh->t_ns : 0, im = p >= 0 ? g_last_mono : sh ? sh->mono_ns : 0;
        printf("POSE %.1f rc %ld pos %.4f %.4f %.4f q %.4f %.4f %.4f %.4f | phost %.4f %.4f %.4f %.4f | cam %d fps %.1f imu-cam clock %.1f ms | fed %llu lost %llu cpu %.1f%% rss %ld light %d detail %d\n",
               (now_ns() - t0) * 1e-9, rc, o[0], o[1], o[2], o[3], o[4], o[5], o[6], sh ? sh->q[0] : 0, sh ? sh->q[1] : 0, sh ? sh->q[2] : 0, sh ? sh->q[3] : 0,
               cam_frames, (cam_frames - f0) * 10.0, cam_t && it ? ((double)(int64_t)(it - cam_t) - (double)(int64_t)(im - cam_mono)) * 1e-6 : 0.0,
               (unsigned long long)fed, (unsigned long long)lost, k ? (cpu - cpu0) / 1000.0 : 0.0, rs, cam_mean, cam_det);
        cpu0 = cpu; f0 = cam_frames;
    }
    run6 = 0; cam_close(); usleep(50000);
    fflush(stdout); _exit(0);   /* the library crashes in its static destructors */
}
