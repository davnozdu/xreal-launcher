#include "menu_buttons.h"
/* Direct pilotless hardware controls for XREAL One Pro:
 *   - Electrochromic lens dimming (/dev/ec ioctls)
 *   - OLED screen power & brightness (/lib/libdisplayservice.so)
 *   - Global audio volume (/lib/libaudio.so -> audio_service)
 *   - Proximity sensor wearing detection (/dev/cap_sensor ioctl)
 *   - Builtin @settings menu page (Brightness, Lens Dimming, Global Volume) */

#include "hw.h"
#include "keys.h"
#include "audio/dp_audio.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define EC_SET_LEFT   0x40026502UL
#define EC_SET_RIGHT  0x40026503UL
#define CAP_GET_STATE 0x80014901UL  /* 1 = near/worn, 2 = far/removed */
#define CAP_GET_CH0   0x80044903UL  /* counts in the low half, long-term average in the high half */
#define CAP_GET_CH1   0x8004490bUL
#define WEAR_LOG      "/usrdata/opt/var/wear.log"

#define CPU_MAX_PATH  "/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq"
#define LAUNCHER_CONF "/usrdata/xreal_launcher.conf"
#define AUTOSTART_KEY "pilot_autostart="

struct hw_settings g_hw = {
    .brightness      = 500,  /* default: maximum brightness */
    .dimming         = 253,  /* default: maximum lens dimming */
    .volume          = 800,  /* default: 80% global volume */
    .auto_brightness = 1,    /* default: ON (camera ALS, OLED only) */
};

static const int k_ec_levels[] = {1, 45, 88, 145, 200, 253};
static const char *k_ec_names[] = {"CLEAR", "20%", "MEDIUM", "60%", "80%", "MAX"};
#define EC_LEVEL_COUNT 6

static void *g_disp_lib = NULL;
static int (*g_set_screen)(int) = NULL;
static int (*g_set_lum)(int) = NULL;

static void *g_aud_lib = NULL;
static int g_aud_ready = 0;
static int (*g_set_vol)(int) = NULL;
static int __attribute__((unused)) (*g_get_vol)(int *) = NULL;

static int g_prox_state = -1;       /* 1 = worn, 0 = removed, -1 = unknown */
static int64_t g_prox_on_since = 0;
static int64_t g_prox_off_since = 0;
static int64_t g_prox_next_poll = 0;
static char g_saved_cpu[32] = {0};

static int64_t hw_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void ensure_disp_lib(void) {
    if (g_disp_lib) return;
    g_disp_lib = dlopen("/lib/libdisplayservice.so", RTLD_NOW | RTLD_GLOBAL);
    if (!g_disp_lib) return;
    g_set_screen = dlsym(g_disp_lib, "NRDisplaySetScreenEnableBsp");
    g_set_lum    = dlsym(g_disp_lib, "NRDisplaySetLuminanceValue");
}

static void ensure_aud_lib(void) {
    if (g_aud_ready) return;
    if (!g_aud_lib) g_aud_lib = dlopen("/lib/libaudio.so", RTLD_NOW | RTLD_GLOBAL);
    if (!g_aud_lib) return;
    int (*a_init)(void) = dlsym(g_aud_lib, "NRAudio_init");
    g_set_vol = dlsym(g_aud_lib, "NRAudioSetVolumeValue");
    g_get_vol = dlsym(g_aud_lib, "NRAudioGetVolumeValue");
    if (a_init) (void)a_init();
    g_aud_ready = 1;
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Last lens level chosen by the light sensor, kept across boots (3 levels: rare writes). */
#define LENS_LAST_PATH "/usrdata/opt/var/lens-last"
static int64_t g_als_manual_until = 0;

static int lens_last_load(void) {
    int v = -1;
    FILE *f = fopen(LENS_LAST_PATH, "r");
    if (f) { if (fscanf(f, "%d", &v) != 1) v = -1; fclose(f); }
    return (v >= 1 && v <= 253) ? v : -1;
}

static void lens_last_save(int ec) {
    static int saved = -2;
    if (saved == -2) saved = lens_last_load();
    if (ec < 1 || ec > 253 || ec == saved) return;
    FILE *f = fopen(LENS_LAST_PATH ".new", "w");
    if (!f) return;
    fprintf(f, "%d\n", ec);
    if (fclose(f) == 0 && rename(LENS_LAST_PATH ".new", LENS_LAST_PATH) == 0) saved = ec;
}

/* Same for the OLED brightness: dpgdc lights the panel at this level too, so auto brightness
 * no longer starts from the manual setting and climbs a minute later. */
#define LUM_LAST_PATH "/usrdata/opt/var/lum-last"
static int lum_last_load(void) {
    int v = -1;
    FILE *f = fopen(LUM_LAST_PATH, "r");
    if (f) { if (fscanf(f, "%d", &v) != 1) v = -1; fclose(f); }
    return (v >= 100 && v <= 500) ? v : -1;
}

static void lum_last_save(int lum) {
    static int saved = -2;
    if (saved == -2) saved = lum_last_load();
    int d = lum - saved;
    if (lum < 100 || lum > 500 || (saved > 0 && d > -30 && d < 30)) return;
    static int64_t next;            /* flash: at most one write a minute */
    if (hw_now_ms() < next) return;
    next = hw_now_ms() + 60000;
    FILE *f = fopen(LUM_LAST_PATH ".new", "w");
    if (!f) return;
    fprintf(f, "%d\n", lum);
    if (fclose(f) == 0 && rename(LUM_LAST_PATH ".new", LUM_LAST_PATH) == 0) saved = lum;
}

void hw_load(void) {
    g_hw.brightness      = 500;
    g_hw.dimming         = 253;
    g_hw.volume          = 800;
    g_hw.auto_brightness = 1;
    FILE *f = fopen(GLASSES_CONF_PATH, "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            if (line[0] == '#') continue;
            char *eq = strchr(line, '=');
            if (!eq) continue;
            *eq = '\0';
            int val = (int)strtol(eq + 1, NULL, 10);
            if (!strcmp(line, "brightness")) g_hw.brightness = clamp_int(val, 0, 500);
            else if (!strcmp(line, "dimming")) g_hw.dimming = clamp_int(val, 1, 253);
            else if (!strcmp(line, "volume")) g_hw.volume = clamp_int(val, 0, 1000);
            else if (!strcmp(line, "auto_brightness")) g_hw.auto_brightness = val ? 1 : 0;
        }
        fclose(f);
    }
    /* Auto brightness: start from the lens level the light sensor chose last time, not
     * the manual "dimming" setting (often 1 = clear). The camera may not run during the
     * first minute (phone OTG brown-out), so without this the lenses stayed clear ~60 s. */
    if (g_hw.auto_brightness && (!g_als_manual_until || hw_now_ms() >= g_als_manual_until)) {
        int last = lens_last_load();
        if (last >= 1) g_hw.dimming = last;
        last = lum_last_load();
        if (last >= 100) g_hw.brightness = last;
    }
}

void hw_save(void) {
    FILE *f = fopen(GLASSES_CONF_PATH, "w");
    if (!f) return;
    fprintf(f, "brightness=%d\ndimming=%d\nvolume=%d\nauto_brightness=%d\n",
            g_hw.brightness, g_hw.dimming, g_hw.volume, g_hw.auto_brightness);
    fclose(f);
}

int hw_set_ec(int duty) {
    duty = clamp_int(duty, 1, 253);
    int fd = open("/dev/ec", O_RDWR);
    if (fd < 0) return -1;
    uint8_t cmd[2] = {(uint8_t)duty, 1};
    int r1 = ioctl(fd, EC_SET_LEFT, cmd);
    int r2 = ioctl(fd, EC_SET_RIGHT, cmd);
    close(fd);
    return (r1 == 0 && r2 == 0) ? 0 : -1;
}

/* ------------------------------------------------ single lens/brightness owner
 * The launcher is the ONLY writer of the EC lens dimming and of the OLED brightness, also
 * while an app (MiniPlay, etc.) runs: launch_app() keeps ticking hw_app_tick(). Apps only
 * signal:
 *   /tmp/xreal_peek       exists while the player's peek mode wants clear lenses;
 *   /tmp/xreal_lens_kick  created when an app turned the panel back on -> re-apply, delete.
 * (2026-12-08: the player, dpgdc and the launcher each wrote EC from their own idea of the
 * state, so the lenses kept "coming back" during tests.) */
#define LENS_PEEK_FLAG "/tmp/xreal_peek"
#define LENS_KICK_FILE "/tmp/xreal_lens_kick"
static int g_lens_ec_written = -1;
static int g_app_mode = 0;          /* 1 while an app owns the panel (screen/CPU are its job) */

static void lens_log(const char *fmt, int a, int b) {
    FILE *f = fopen("/tmp/lens.log", "a");
    if (!f) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(f, "%ld.%01ld ", (long)ts.tv_sec, ts.tv_nsec / 100000000L);
    fprintf(f, fmt, a, b);
    fputc('\n', f);
    fclose(f);
}

static int lens_wanted_ec(void) {
    if (g_prox_state == 0) return 1;                 /* removed: clear, no EC drive */
    if (access(LENS_PEEK_FLAG, F_OK) == 0) return 1; /* peek: see-through */
    return g_hw.dimming;
}

/* force: write even if unchanged (others may have reset the hardware). */
static void lens_apply(int force) {
    int duty = lens_wanted_ec();
    if (!force && duty == g_lens_ec_written) return;
    if (duty != g_lens_ec_written) lens_log("ec %d (was %d)", duty, g_lens_ec_written);
    if (hw_set_ec(duty) == 0) g_lens_ec_written = duty;
}

int hw_set_brightness(int val) {
    val = clamp_int(val, 0, 500);
    ensure_disp_lib();
    if (!g_set_lum) return -1;
    return g_set_lum(val);
}

int hw_set_screen(int on) {
    ensure_disp_lib();
    if (!g_set_screen) return -1;
    return g_set_screen(on ? 1 : 0);
}

int hw_set_volume(int val) {
    val = clamp_int(val, 0, 1000);
    ensure_aud_lib();
    if (!g_set_vol) return -1;
    return g_set_vol(val);
}

int hw_is_worn(void) {
    int fd = open("/dev/cap_sensor", O_RDWR);
    if (fd < 0) return -1;
    uint8_t state = 0;
    int rc = ioctl(fd, CAP_GET_STATE, &state);
    close(fd);
    if (rc != 0) return -1;
    if (state == 1) return 1;
    if (state == 2) return 0;
    return -1;
}

/* Boot grace for the camera ALS only: no camera inrush during the first minute.
 * The unworn CPU power save is NOT deferred: measured 2026-12-08, keeping 1272 MHz through
 * the boot made a phone's OTG supply brown the glasses out (7 aborted boots in a row),
 * capping to 504 MHz right away boots cleanly. */
#define ALS_BOOT_GRACE_S        8
#define ALS_BOOT_GRACE_RETRY_S 60

static double hw_uptime_s(void) {
    double up = 0;
    FILE *f = fopen("/proc/uptime", "r");
    if (f) {
        if (fscanf(f, "%lf", &up) != 1) up = 0;
        fclose(f);
    }
    return up;
}

/* The first light measurement comes 8 s after power-on. If the previous boot died early
 * (boot-guard counter above 1, e.g. a weak phone OTG supply), wait the old minute instead. */
static int als_boot_grace_over(void) {
    static int grace = 0;
    if (!grace) {
        int n = 0;
        FILE *f = fopen("/usrdata/opt/var/boot-attempts", "r");
        if (f) { if (fscanf(f, "%d", &n) != 1) n = 0; fclose(f); }
        grace = n > 1 ? ALS_BOOT_GRACE_RETRY_S : ALS_BOOT_GRACE_S;
    }
    return hw_uptime_s() >= grace;
}

static void hw_set_powersave(int save) {
    if (save) {
        int rfd = open(CPU_MAX_PATH, O_RDONLY);
        if (rfd >= 0) {
            ssize_t n = read(rfd, g_saved_cpu, sizeof(g_saved_cpu) - 1);
            close(rfd);
            if (n > 0) g_saved_cpu[n] = '\0';
        }
        int wfd = open(CPU_MAX_PATH, O_WRONLY);
        if (wfd >= 0) {
            ssize_t wr = write(wfd, "504000\n", 7);
            (void)wr;
            close(wfd);
        }
    } else if (g_saved_cpu[0]) {
        int wfd = open(CPU_MAX_PATH, O_WRONLY);
        if (wfd >= 0) {
            ssize_t wr = write(wfd, g_saved_cpu, strlen(g_saved_cpu));
            (void)wr;
            close(wfd);
        }
        g_saved_cpu[0] = '\0';
    }
}

/* --------------------------------------------- IMX681 camera ALS (OLED only) */

#define ALS_HELPER_BIN         "/usrdata/opt/bin/xreal_als"
#define ALS_SOCK_PATH          "/tmp/xreal_als.sock"
/* Every probe of our own starts the camera, so 25 s apart. While sixd (head position) runs it
 * publishes the light of its frames several times a second and asking costs nothing: every second. */
#define ALS_POLL_INTERVAL_MS   25000
#define ALS_POLL_FAST_MS       1000
#define ALS_GRAY_PATH          "/dev/shm/xreal_graylux"
#define ALS_REAPPLY_MS         25000
#define ALS_DARK_LUX           0.6
#define ALS_PROBE_TIMEOUT_MS   5000   /* stage A (~1 s) + dark/anti-drift stage B (~2 s) */
#define ALS_MANUAL_PAUSE_MS    (15 * 60 * 1000)
#define ALS_HYST_STEP          30
#define ALS_SMOOTH_STEP        40
#define ALS_EC_SMOOTH_STEP     64

static pid_t   g_als_pid = -1;     /* >0 if fallback child, 0 if daemon socket active, -1 if idle */
static int     g_als_fd = -1;
static int64_t g_als_started_at = 0;
static int64_t g_als_next_probe = 0;
static int     g_als_target = -1;
static int     g_als_ec_target = -1;
static int     g_als_have_sample = 0;
static int     g_als_interval_ms = ALS_POLL_INTERVAL_MS;

/* sixd is publishing (dp/gray_lux.h: u32 magic, pad; u64 monotonic ns) */
static int als_gray_fresh(void) {
    static const volatile uint64_t *g;
    if (!g) {
        int fd = open(ALS_GRAY_PATH, O_RDONLY);
        if (fd < 0) return 0;
        void *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
        if (m == MAP_FAILED) return 0;
        g = m;
    }
    int64_t age = hw_now_ms() - (int64_t)(g[1] / 1000000);
    return (uint32_t)g[0] == 0x584c5247u && age < 3000;
}

static int als_ec_for_lux(double lux) {
    /* User rule (2026-12-08): lenses see-through only at night, otherwise fully dark.
     * The camera AE is coarse: exposure sits at 33.3 ms indoors and the gain steps 3x/2x/1x,
     * so an ordinary daylight room reads lux 1.35 (2x) and a covered camera / night 0.9 (3x)
     * before stage B scales it down. Night -> clear, dim evening -> 20%, anything else -> MAX. */
    if (lux < ALS_DARK_LUX) return k_ec_levels[0]; /* OFF (1)   */
    if (lux < 1.2)  return k_ec_levels[1];         /* 20%  (45) */
    return k_ec_levels[5];                         /* MAX (253) */
}

static void als_start_probe(int64_t now_ms) {
    if (g_als_pid >= 0) return;
    if (!g_hw.auto_brightness) return;
    if (access("/dev/camera_plug_detect_imx681", F_OK) != 0) return;

    /* Fast path: connect non-blockingly to resident xreal_als --daemon socket */
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd >= 0) {
        fcntl(sfd, F_SETFL, O_NONBLOCK);
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, ALS_SOCK_PATH, sizeof(addr.sun_path) - 1);
        if (connect(sfd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            g_als_pid = 0;
            g_als_fd = sfd;
            g_als_started_at = now_ms;
            return;
        }
        close(sfd);
    }

    /* Fallback: one-shot child if daemon is not started yet */
    if (access(ALS_HELPER_BIN, X_OK) != 0) return;
    int pfd[2];
    if (pipe(pfd) != 0) return;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return;
    }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], 1);
        for (int fd = 3; fd < 64; fd++) close(fd);
        execl(ALS_HELPER_BIN, "xreal_als", (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    g_als_pid = pid;
    g_als_fd = pfd[0];
    g_als_started_at = now_ms;
}

/* Room light sitting on a threshold (1.16 / 1.24 around 1.2) made the lenses flip between two
 * levels on every measurement: leave the current level only when 20 % past the threshold. */
static int als_ec_steady(double lux) {
    int cur = g_als_have_sample ? g_als_ec_target : lens_last_load();
    int t = als_ec_for_lux(lux);
    if (cur < 1 || t == cur) return t;
    return als_ec_for_lux(t > cur ? lux / 1.2 : lux * 1.2) == cur ? cur : t;
}

static void als_handle_line(const char *buf) {
    int target = -1;
    double lux = 0, ym = 0, exp_ms = 0, gain_x = 0;
    if (strncmp(buf, "ALS ", 4) == 0) {
        char *p = (char *)(buf + 4);
        target = (int)strtol(p, &p, 10);
        lux    = strtod(p, &p);
        ym     = strtod(p, &p);
        exp_ms = strtod(p, &p);
        gain_x = strtod(p, &p);
    }
    if (target >= 100 && target <= 500) {
        int ec_target = als_ec_steady(lux);
        g_als_interval_ms = als_gray_fresh() ? ALS_POLL_FAST_MS : ALS_POLL_INTERVAL_MS;
        if (g_als_interval_ms == ALS_POLL_FAST_MS && g_als_have_sample) {
            /* a hand passing the camera must not flip the lenses: two readings in a row */
            static int ec_seen = -1;
            int seen = ec_seen;
            ec_seen = ec_target;
            if (seen != ec_target) ec_target = g_als_ec_target;
        }
        int diff = target - g_hw.brightness;
        if (diff < 0) diff = -diff;
        /* schedule from the result (the probe itself may take a few seconds) */
        if (g_prox_state != 0 && g_als_next_probe > 0) g_als_next_probe = hw_now_ms() + g_als_interval_ms;
        if (!g_als_have_sample || diff >= ALS_HYST_STEP) {
            g_als_target = target;
            lum_last_save(target);
            if (g_prox_state == 0) g_hw.brightness = g_als_target;
        }
        if (!g_als_have_sample || ec_target != g_als_ec_target) {
            g_als_ec_target = ec_target;
            lens_last_save(ec_target);
            if (g_prox_state == 0) g_hw.dimming = g_als_ec_target;
        }
        /* Always re-apply current brightness/EC to hardware when worn (recovers if dpgdc reset pipeline),
         * but not on every fast reading: a luminance write makes the panel reload its gamma */
        static int64_t reapply_at;
        if (g_prox_state != 0 && hw_now_ms() >= reapply_at) {
            reapply_at = hw_now_ms() + ALS_REAPPLY_MS - 1000;
            hw_set_brightness(g_hw.brightness);
            lens_apply(1);
        }
        g_als_have_sample = 1;
        FILE *lf = fopen("/tmp/als.log", "w");
        if (lf) {
            fprintf(lf, "Y=%.1f exp=%.2fms gain=%.2fx lux=%.3f target=%d cur=%d ec=%d/%d worn=%d next=%ds\n",
                    ym, exp_ms, gain_x, lux, target, g_hw.brightness,
                    g_hw.dimming, ec_target, g_prox_state, g_als_interval_ms / 1000);
            fclose(lf);
        }
    }
}

static void als_tick(int64_t now_ms) {
    /* 1. Collect active daemon socket or fallback child without blocking */
    if (g_als_pid == 0 && g_als_fd >= 0) {
        struct pollfd pf = {.fd = g_als_fd, .events = POLLIN};
        int ready = poll(&pf, 1, 0);
        if (ready > 0) {
            char buf[128];
            ssize_t n = read(g_als_fd, buf, sizeof(buf) - 1);
            close(g_als_fd);
            g_als_fd = -1;
            g_als_pid = -1;
            if (n > 0) {
                buf[n] = '\0';
                als_handle_line(buf);
            }
        } else if (now_ms - g_als_started_at >= ALS_PROBE_TIMEOUT_MS) {
            close(g_als_fd);
            g_als_fd = -1;
            g_als_pid = -1;
        }
    } else if (g_als_pid > 0) {
        int st = 0;
        pid_t r = waitpid(g_als_pid, &st, WNOHANG);
        if (r == 0 && now_ms - g_als_started_at >= ALS_PROBE_TIMEOUT_MS) {
            kill(g_als_pid, SIGKILL);
            waitpid(g_als_pid, &st, 0);
            r = g_als_pid;
        }
        if (r != 0) {
            char buf[128];
            ssize_t n = (g_als_fd >= 0) ? read(g_als_fd, buf, sizeof(buf) - 1) : -1;
            if (g_als_fd >= 0) { close(g_als_fd); g_als_fd = -1; }
            g_als_pid = -1;
            if (n > 0) {
                buf[n] = '\0';
                als_handle_line(buf);
            }
        }
    }

    if (!g_hw.auto_brightness) return;
    if (g_als_manual_until && now_ms < g_als_manual_until) return;

    /* 2. Smoothly step OLED brightness & EC lens dimming toward ALS targets while worn.
     * Unknown (-1) counts as worn: plugged in while already on the head, the sensor says
     * nothing until the next touch, and the light was then measured once and never again. */
    if (g_prox_state != 0 && g_als_target >= 0 && g_hw.brightness != g_als_target) {
        int d = g_als_target - g_hw.brightness;
        if (d > ALS_SMOOTH_STEP) d = ALS_SMOOTH_STEP;
        else if (d < -ALS_SMOOTH_STEP) d = -ALS_SMOOTH_STEP;
        g_hw.brightness = clamp_int(g_hw.brightness + d, 0, 500);
        hw_set_brightness(g_hw.brightness);
    }
    if (g_prox_state != 0 && g_als_ec_target >= 1 && g_hw.dimming != g_als_ec_target) {
        int d = g_als_ec_target - g_hw.dimming;
        if (d > ALS_EC_SMOOTH_STEP) d = ALS_EC_SMOOTH_STEP;
        else if (d < -ALS_EC_SMOOTH_STEP) d = -ALS_EC_SMOOTH_STEP;
        g_hw.dimming = clamp_int(g_hw.dimming + d, 1, 253);
        lens_apply(0);
    }

    /* 3. Schedule next periodic probe ONLY when worn (plus one-shot boot pre-probe with retry).
     * No camera during the first minute after boot: its inrush on top of the boot load
     * browns out a phone's OTG supply and the glasses never enumerate (a laptop copes). */
    if (g_als_pid < 0 && als_boot_grace_over()) {
        static int boot_retries = 0;
        if (!g_als_have_sample && (g_als_next_probe == 0 || (g_als_next_probe > 0 && now_ms >= g_als_next_probe))) {
            als_start_probe(now_ms);
            if (g_prox_state == 1) g_als_next_probe = now_ms + g_als_interval_ms;
            else if (++boot_retries < 3) g_als_next_probe = now_ms + 5000;
            else g_als_next_probe = g_prox_state != 0 ? now_ms + g_als_interval_ms : -1;
        } else if (g_als_next_probe > 0 && now_ms >= g_als_next_probe) {
            if (g_prox_state != 0) {
                als_start_probe(now_ms);
                g_als_next_probe = now_ms + g_als_interval_ms;
            } else {
                g_als_next_probe = -1; /* stay idle while unworn */
            }
        }
    }
}

void hw_boot_ec(void) {
    hw_load();
    int worn = hw_is_worn();
    int duty = (worn == 0) ? 1 : g_hw.dimming;
    if (hw_set_ec(duty) == 0) {
        g_lens_ec_written = duty;
        lens_log("boot ec %d (worn %d)", duty, worn);
    }
}

void hw_apply_active(void) {
    hw_load();
    int64_t now = hw_now_ms();
    int worn = hw_is_worn();
    if (worn == 0) {
        g_prox_state = 0;
        lens_apply(1);
        hw_set_screen(0);
        hw_set_powersave(1);
        /* Pre-measure ambient light right after boot while user is about to put glasses on */
        if (g_hw.auto_brightness && als_boot_grace_over()) als_start_probe(now);
    } else {
        g_prox_state = 1;
        hw_set_powersave(0);
        hw_set_screen(1);
        hw_set_brightness(g_hw.brightness);
        lens_apply(1);
        hw_set_volume(g_hw.volume);
        /* Auto-recenter 3DoF (Anchor) when glasses are put back on */
        {
            int rfd = open("/tmp/pose_recenter", O_WRONLY | O_CREAT, 0644);
            if (rfd >= 0) close(rfd);
        }
        if (g_hw.auto_brightness) {
            if (als_boot_grace_over()) {
                als_start_probe(now);
                g_als_next_probe = now + ALS_POLL_INTERVAL_MS;
            } else {
                g_als_next_probe = 0; /* first probe once the boot grace is over */
            }
        }
    }
}

static double conf_get(const char *key, double def);

/* The chip decides "worn / removed" itself and that byte flaps for a few seconds when the
 * contact weakens, so the raw numbers are logged: worn saturates both channels (4095), away
 * sits at the chip's own baseline (counts == LTA). One line per second, rotated at 256 KB. */
static void wear_log(int worn) {
    static int64_t next;
    int64_t now = hw_now_ms();
    if (now < next) return;
    next = now + 1000;
    int fd = open("/dev/cap_sensor", O_RDWR);
    if (fd < 0) return;
    uint32_t c0 = 0, c1 = 0;
    int r0 = ioctl(fd, CAP_GET_CH0, &c0);
    int r1 = ioctl(fd, CAP_GET_CH1, &c1);
    close(fd);
    int lf = open(WEAR_LOG, O_RDONLY);
    if (lf >= 0) {
        off_t sz = lseek(lf, 0, SEEK_END);
        close(lf);
        if (sz > 256 * 1024) rename(WEAR_LOG, WEAR_LOG ".1");
    }
    FILE *f = fopen(WEAR_LOG, "a");
    if (!f) return;
    fprintf(f, "%lld %d %u %u %u %u %d%d\n", (long long)(now / 1000), worn,
            r0 == 0 ? c0 & 0xffff : 0, r0 == 0 ? c0 >> 16 : 0,
            r1 == 0 ? c1 & 0xffff : 0, r1 == 0 ? c1 >> 16 : 0, r0, r1);
    fclose(f);
}

void hw_proximity_tick(int64_t now_ms, int pilot_unloaded) {
    static int64_t g_recenter_at = 0;
    if (!pilot_unloaded) {
        g_prox_state = -1;
        g_prox_on_since = 0;
        g_prox_off_since = 0;
        g_recenter_at = 0;
        return;
    }
    if (g_recenter_at && now_ms >= g_recenter_at) {
        g_recenter_at = 0;
        if (g_prox_state == 1) {
            int rfd = open("/tmp/pose_recenter", O_WRONLY | O_CREAT, 0644);
            if (rfd >= 0) close(rfd);
        }
    }
    if (now_ms < g_prox_next_poll) return;
    /* Missing polls cannot confirm continuous removal. */
    if (now_ms - g_prox_next_poll > 375) g_prox_off_since = 0;
    g_prox_next_poll = now_ms + 125;

    int worn = hw_is_worn();
    if (worn < 0) {
        g_prox_off_since = g_prox_on_since = 0;
        als_tick(now_ms); /* no word from the sensor until the first touch: still measure the light */
        return;
    }

    if (worn == 1) {
        g_prox_off_since = 0;
        if (g_prox_on_since == 0) g_prox_on_since = now_ms;
        if (g_prox_state != 1 && now_ms - g_prox_on_since >= 500) {
            g_prox_state = 1;
            if (!g_app_mode) {
                hw_set_powersave(0);
                hw_set_screen(1);
            }
            hw_set_brightness(g_hw.brightness);
            lens_apply(1);
            lens_log("worn (app %d)%c", g_app_mode, ' ');
            /* Recenter right away AND again 800 ms later once the glasses settle on the nose */
            {
                int rfd = open("/tmp/pose_recenter", O_WRONLY | O_CREAT, 0644);
                if (rfd >= 0) close(rfd);
            }
            g_recenter_at = now_ms + 800;
            /* Clear manual override and trigger a fresh ALS probe 500 ms after putting on */
            g_als_manual_until = 0;
            g_als_interval_ms = ALS_POLL_INTERVAL_MS;
            if (g_hw.auto_brightness) g_als_next_probe = now_ms + 500;
        }
    } else {
        g_prox_on_since = 0;
        g_recenter_at = 0;
        if (g_prox_off_since == 0) g_prox_off_since = now_ms;
        /* The SX920x reports "far" for a moment whenever the skin contact weakens (head
         * movement, baseline re-tuning). Clearing the lenses and blanking the panel on a 3 s
         * reading made the picture vanish while the glasses sat on the nose, so the default
         * confirmation is 15 s now; /usrdata/xreal_launcher.conf: prox_off_s. */
        static int off_ms = -1;
        if (off_ms < 0) {
            double v = conf_get("prox_off_s", 15);
            off_ms = (int)(v < 2 ? 2 : (v > 120 ? 120 : v)) * 1000;
        }
        if (g_prox_state != 0 && now_ms - g_prox_off_since >= off_ms) {
            g_prox_state = 0;
            g_als_next_probe = 0; /* stop periodic probes while unworn */
            lens_apply(1);
            lens_log("removed (app %d) after %ld ms", g_app_mode, (long)(now_ms - g_prox_off_since));
            if (!g_app_mode) {
                hw_set_screen(0);
                hw_set_powersave(1);
            }
        }
    }
    if (access(LENS_KICK_FILE, F_OK) == 0) { /* app turned the panel back on */
        unlink(LENS_KICK_FILE);
        if (g_prox_state == 1) {
            hw_set_brightness(g_hw.brightness);
            lens_apply(1);
            lens_log("kick: brightness %d ec %d", g_hw.brightness, g_lens_ec_written);
        }
    }
    lens_apply(0); /* peek flag changes */
    if (!access("/tmp/debug-wear", F_OK)) wear_log(g_prox_state);
    als_tick(now_ms);
}

void hw_app_tick(int64_t now_ms, int pilot_unloaded) {
    g_app_mode = 1;
    hw_proximity_tick(now_ms, pilot_unloaded);
    g_app_mode = 0;
}

void hw_lens_reset_flags(void) {
    unlink(LENS_PEEK_FLAG);
}

/* ------------------------------------------- 1 kHz temple-tap gesture reader */

struct tap_pose_shm {
    volatile uint32_t seq;
    volatile uint32_t valid;
    volatile uint64_t t_ns;
    volatile uint64_t mono_ns;
    volatile float    q[4];
    volatile float    pos[3];
    volatile uint64_t packets;
    volatile uint32_t tap_seq;
    volatile uint32_t tap_count;
    volatile uint32_t tap_side;
    volatile float    tap_peak;
    volatile float    tap_hx;
};

int hw_poll_temple_tap(int *out_count, char *out_side) {
    static struct tap_pose_shm *sh = NULL;
    static uint32_t last_seq = 0;
    static int inited = 0;

    if (!sh) {
        int fd = open("/dev/shm/xreal_pose", O_RDONLY);
        if (fd < 0) return 0;
        void *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
        if (m == MAP_FAILED) return 0;
        sh = (struct tap_pose_shm *)m;
    }

    /* phost rewrites the tap fields inside its pose seqlock: copy them consistently */
    uint32_t s1, s2, tseq, cnt, side;
    float peak, hx;
    int tries = 0;
    do {
        s1 = sh->seq; __sync_synchronize();
        tseq = sh->tap_seq;
        cnt = sh->tap_count;
        side = sh->tap_side;
        peak = sh->tap_peak;
        hx = sh->tap_hx;
        __sync_synchronize(); s2 = sh->seq;
    } while ((s1 != s2 || (s1 & 1)) && ++tries < 8);
    if (tries >= 8) return 0;
    if (!inited) { last_seq = tseq; inited = 1; return 0; }
    if (tseq == last_seq) return 0;
    last_seq = tseq;

    FILE *lf = fopen("/tmp/tap.log", "a");
    if (lf) {
        fprintf(lf, "seq=%u side=%c count=%u peak=%.1f hx=%.1f worn=%d\n",
                tseq, (side == 'R' || side == 'L') ? (char)side : '?',
                cnt, peak, hx, g_prox_state);
        fclose(lf);
    }

    /* Safety: only trigger gestures when glasses are actually worn */
    if (g_prox_state != 1) return 0;
    if (cnt < 2 || cnt > 4) return 0;
    if (side != 'R' && side != 'L') return 0;

    if (out_count) *out_count = (int)cnt;
    if (out_side)  *out_side  = (char)side;
    return 1;
}

/* --------------------------------------------------------- @settings UI */

static int ec_index_of(int duty) {
    int best = EC_LEVEL_COUNT - 1;
    int best_diff = 999;
    for (int i = 0; i < EC_LEVEL_COUNT; i++) {
        int diff = duty - k_ec_levels[i];
        if (diff < 0) diff = -diff;
        if (diff < best_diff) {
            best_diff = diff;
            best = i;
        }
    }
    return best;
}

static void draw_bar(struct osd *d, int x, int y, int w, int h, int pct, int active) {
    osd_fill(d, x, y, w, h, 36);
    int fill = (w - 4) * clamp_int(pct, 0, 100) / 100;
    if (fill > 0) {
        if (active) osd_box(d, x + 2, y + 2, fill, h - 4, 80, 210, 255);
        else osd_fill(d, x + 2, y + 2, fill, h - 4, 175);
    }
}

/* The launcher config is the single source of truth for these switches; dpgdc re-reads
 * follow_* and dp_distance_cm by mtime, the boot ones apply on the next boot. */
static double conf_get(const char *key, double def) {
    FILE *f = fopen(LAUNCHER_CONF, "r");
    if (!f) return def;
    char line[200];
    size_t kl = strlen(key);
    double value = def;
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, key, kl) && line[kl] == '=') value = strtod(line + kl + 1, NULL);
    }
    fclose(f);
    return value;
}

static void conf_set(const char *key, const char *val) {
    const char *tmp = LAUNCHER_CONF ".new";
    FILE *in = fopen(LAUNCHER_CONF, "r");
    FILE *out = fopen(tmp, "w");
    if (!out) {
        if (in) fclose(in);
        return;
    }
    size_t kl = strlen(key);
    int found = 0;
    if (in) {
        char line[400];
        while (fgets(line, sizeof(line), in)) {
            if (!strncmp(line, key, kl) && line[kl] == '=') {
                if (!found) fprintf(out, "%s=%s\n", key, val);
                found = 1;
            } else {
                fputs(line, out);
            }
        }
        fclose(in);
    }
    if (!found) fprintf(out, "%s=%s\n", key, val);
    fclose(out);
    rename(tmp, LAUNCHER_CONF);
    sync();
}

static int autostart_get(void) { return conf_get("pilot_autostart", 1) != 0; }
static void autostart_set(int value) {
    conf_set("pilot_autostart", value ? "1" : "0");
    /* Pilot's run script honours this flag from the very next boot (S47-dp re-syncs it) */
    if (value) unlink("/etc/services/pilot/down");
    else close(open("/etc/services/pilot/down", O_WRONLY | O_CREAT, 0644));
    sync();
}

static void toggle_key(const char *key, int def) {
    conf_set(key, conf_get(key, def) != 0 ? "0" : "1");
}

/* DP Refresh (dp_hz): which refresh rates the glasses offer the host over DP. 120/90/60 = an
 * EDID with only that rate (macOS otherwise always takes 60), 0 = AUTO = the boot EDID
 * (90/60/120, the host picks). Applied at boot by S47-dp and live from the menus through
 * dp-edid.sh, which falls back to the boot EDID if the host does not come back. */
static void run_detached(const char *script, const char *arg);
static const int k_hz_cycle[4] = {120, 90, 60, 0};
static int dp_hz_get(void) {
    int v = (int)conf_get("dp_hz", 120);
    return (v == 120 || v == 90 || v == 60 || v == 0) ? v : 120;
}
static const char *dp_hz_edid(int hz) { return hz == 120 ? "4" : hz == 90 ? "3" : hz == 60 ? "1" : "9"; }
#define WIDE_FLAG "/tmp/dp_wide"
static int tmp_flag_get(const char *path, int max) {
    int v = 0;
    FILE *f = fopen(path, "r");
    if (f) { char l[16]; if (fgets(l, sizeof l, f)) v = (int)strtol(l, NULL, 10); fclose(f); }
    return v < 0 || v > max ? 0 : v;
}
static void tmp_flag_set(const char *path, int v) {
    if (!v) { unlink(path); return; }
    FILE *f = fopen(path, "w");
    if (f) { fprintf(f, "%d\n", v); fclose(f); }
}
static void dp_hz_cycle(void) {
    unlink(WIDE_FLAG);
    int cur = dp_hz_get(), i = 0;
    while (i < 4 && k_hz_cycle[i] != cur) i++;
    int next = k_hz_cycle[(i + 1) % 4];
    char v[8];
    snprintf(v, sizeof(v), "%d", next);
    conf_set("dp_hz", v);
    run_detached("/usrdata/opt/bin/dp-edid.sh", dp_hz_edid(next));
}
static void dp_hz_label(char *out, size_t n) {
    int hz = dp_hz_get();
    if (hz) snprintf(out, n, "%d Hz", hz);
    else snprintf(out, n, "AUTO");
}

int hw_dp3d_get(void) {
    int m = (int)conf_get("dp_3d", 0);
    return (m < 0 || m > 3) ? 0 : m;
}
void hw_dp3d_cycle(void) {
    int cur = hw_dp3d_get();
    int next = (cur + 1) % 4;
    char v[8];
    snprintf(v, sizeof(v), "%d", next);
    conf_set("dp_3d", v);
    int wide = tmp_flag_get(WIDE_FLAG, 3);
    unlink(WIDE_FLAG);
    if (next == 3) run_detached("/usrdata/opt/bin/dp-edid.sh", "5");
    else if (cur == 3 || wide) run_detached("/usrdata/opt/bin/dp-edid.sh", dp_hz_edid(dp_hz_get()));
}
const char *hw_dp3d_name(int mode) {
    return mode == 1 ? "SBS" : mode == 2 ? "TOP-BOTTOM" : mode == 3 ? "FULL-SBS" : "OFF";
}

int hw_depth3d_get(void) {
    int m = (int)conf_get("depth3d", 0);
    return (m < 0 || m > 4) ? 0 : m;
}
void hw_depth3d_cycle(void) {
    int next = (hw_depth3d_get() + 1) % 5;
    char v[8];
    snprintf(v, sizeof(v), "%d", next);
    conf_set("depth3d", v);
}
const char *hw_depth3d_name(int mode) {
    static const char *const n[5] = {"OFF", "GENTLE", "BALANCED", "STRONG", "BOOST"};
    return (mode >= 0 && mode < 5) ? n[mode] : "OFF";
}
int hw_depthmodel_get(void) { return conf_get("depth3d_model", 0) != 0; }
void hw_depthmodel_cycle(void) { conf_set("depth3d_model", hw_depthmodel_get() ? "0" : "1"); }
const char *hw_depthmodel_name(int mode) { return mode ? "OLD 1.9" : "NEW 2.0"; }

/* USB Tunnel (xreal-xbulk): an extra raw USB bulk interface that XREAL Stream uses instead of
 * the USB network when it is there. Off by default; the stock network path is always kept.
 * Switching re-binds the USB gadget (a 1-2 s reconnect); the scripts roll back on failure. */
#define XBULK_DIR "/usrdata/opt/xbulk"
int hw_internet_tunnel(void) {
    return conf_get("usb_tunnel", 0) != 0 && conf_get("internet_tunnel", 0) != 0 &&
           access(XBULK_DIR "/libxtun.so", R_OK) == 0;
}

/* runs a script detached (double fork, own session): the launcher never waits on it */
static void run_detached(const char *script, const char *arg) {
    if (access(script, X_OK) != 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        if (fork() == 0) {
            execl("/bin/sh", "sh", script, arg, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    if (pid > 0) (void)waitpid(pid, NULL, 0);
}

/* "Internet via Tunnel" for the whole system: libxtun.so via /etc/ld.so.preload (RAM-only
 * bind mount, see xbulk-preload.sh); processes started from now on */
static void hw_preload_apply(void) {
    run_detached(XBULK_DIR "/xbulk-preload.sh", hw_internet_tunnel() ? "on" : "off");
}

void hw_tunnel_apply(void) {
    int on = conf_get("usb_tunnel", 0) != 0;
    const char *script = on ? XBULK_DIR "/xbulk-up.sh" : XBULK_DIR "/xbulk-down.sh";
    if (on || access("/sys/kernel/config/usb_gadget/g0/configs/b.1/f_xbulk", F_OK) == 0)
        run_detached(script, NULL);
    hw_preload_apply();
}

/* settings rows: 0-2 bars (hw), 3-5 switches, 6-7 bars (DP 3DoF), 8-11 switches (DP Profile / HDR /
 * Auto Brightness / Color Tone), 12-13 switches (USB Tunnel / Internet via Tunnel);
 * id 14 = DP-menu-only +/- keys switch */
static void depth_tune(struct osd *d, int fd, int alt);

/* id 22: sharpness of the DP picture in the input scaler (dpgdc, dp/dp_sharp.h) */
static const char *const k_sharp_names[5] = {"FACTORY", "LIGHT", "CRISP", "STRONG", "SOFT"};
static int sharp_get(void) {
    int v = (int)conf_get("dp_sharp", 0);
    return v < 0 || v > 4 ? 0 : v;
}
/* id 30: how the anchored screen centres itself (dpgdc, dp/dp_center.h) */
static const char *const k_center_names[3] = {"OFF", "SOFT", "FAST"};
static int center_get(void) {
    int v = (int)conf_get("auto_center", 1);
    return v < 0 || v > 2 ? 1 : v;
}
/* id 26: blue light filter (dpgdc, dp/dp_wide.h); ids 27, 28: flags in /tmp, gone after a reboot */
static const char *const k_night_names[5] = {"OFF", "LIGHT", "MEDIUM", "STRONG", "MAX"};
static int night_get(void) {
    int v = (int)conf_get("night_filter", 0);
    return v < 0 || v > 4 ? 0 : v;
}
static const char *const k_mini_names[3] = {"OFF", "LEFT", "RIGHT"};
static void mini_cycle(void) { tmp_flag_set("/tmp/dp_mini", (tmp_flag_get("/tmp/dp_mini", 2) + 1) % 3); }
static const char *const k_wide_names[4] = {"OFF", "21:9", "32:9", "TALL"};
static void wide_cycle(void) {      /* the DP picture goes away for 2-4 s while the host re-reads the EDID */
    static const char *const edid[4] = {NULL, "41", "5", "80"};
    int next = (tmp_flag_get(WIDE_FLAG, 3) + 1) % 4;
    if (hw_dp3d_get()) conf_set("dp_3d", "0");
    tmp_flag_set(WIDE_FLAG, next);
    run_detached("/usrdata/opt/bin/dp-edid.sh", next ? edid[next] : dp_hz_edid(dp_hz_get()));
}
/* id 23: SoC temperature the CPU clock is held under (cpufreqd.sh); value = now / limit */
#define TEMP_LIMIT_DEF 58
static int temp_now(void) {
    int t = -1;
    FILE *f = fopen("/tmp/xreal-temp", "r");
    if (f) { char l[64]; if (fgets(l, sizeof l, f)) t = (int)strtol(l, NULL, 10); fclose(f); }
    return t > 0 && t < 126 ? t : -1;
}
static void temp_label(char *o, size_t n) {
    int t = temp_now(), lim = (int)conf_get("cpu_temp_limit", TEMP_LIMIT_DEF);
    char a[8] = "--", b[8] = "OFF";
    if (t > 0) snprintf(a, sizeof a, "%d", t);
    if (lim > 0) snprintf(b, sizeof b, "%d", lim);
    snprintf(o, n, "%s / %s C", a, b);
}
static void temp_limit_cycle(void) {
    static const int k[] = {54, 58, 62, 66, 0};
    int lim = (int)conf_get("cpu_temp_limit", TEMP_LIMIT_DEF), i = 0;
    while (i < 5 && k[i] != lim) i++;
    char v[8];
    snprintf(v, sizeof v, "%d", i < 5 ? k[(i + 1) % 5] : TEMP_LIMIT_DEF);
    conf_set("cpu_temp_limit", v);
}
#define ROW_IS_SWITCH(r) (((r) >= 3 && (r) <= 5) || ((r) >= 8 && (r) <= 13))
/* everything but the rows with a bar: brightness, lenses, volume, follow, distance, SBS depth */
#define ITEM_IS_SWITCH(id) ((id) > 2 && (id) != 6 && (id) != 7 && (id) != 16)
static const char *const k_tone_names[3] = {"FACTORY", "COOL", "COLD"};
#define TAU_MIN 0.3
#define TAU_MAX 3.0
#define DIST_MIN 2.0
#define DIST_MAX 10.0
#define DEPTH_STEP 8
#define DEPTH_MAX 80

static void row_toggle(int row) {
    if (row == 3) autostart_set(!autostart_get());
    else if (row == 4) toggle_key("dp_at_boot", 0);
    else if (row == 5) {
        int m = ((int)conf_get("follow_mode", 1) + 1) % 3;
        char v[8];
        snprintf(v, sizeof(v), "%d", m);
        conf_set("follow_mode", v);
    } else if (row == 8) {
        int p = ((int)conf_get("dp_profile", 0) + 1) % 6;
        char v[8];
        snprintf(v, sizeof(v), "%d", p);
        conf_set("dp_profile", v);
    } else if (row == 9) {
        toggle_key("dp_hdr", 0);
    } else if (row == 10) {
        g_hw.auto_brightness = !g_hw.auto_brightness;
        g_als_manual_until = 0;
        if (g_hw.auto_brightness) {
            int64_t now = hw_now_ms();
            g_als_have_sample = 0;
            g_als_next_probe = now;
        }
        hw_save();
    } else if (row == 11) {
        int t = ((int)conf_get("color_tone", 0) + 1) % 3;
        char v[8];
        snprintf(v, sizeof(v), "%d", t);
        conf_set("color_tone", v);
    } else if (row == 12) {
        toggle_key("usb_tunnel", 0);
        hw_tunnel_apply();
    } else if (row == 13) {
        toggle_key("internet_tunnel", 0);   /* used for apps started from now on */
        hw_preload_apply();
    } else if (row == 14) {
        toggle_key("dp_keys_zoom", 1);
    } else if (row == 15) {
        hw_dp3d_cycle();
    } else if (row == 18) {
        if (access(DP_AUDIO_FLAG, F_OK) == 0) unlink(DP_AUDIO_FLAG);
        else {
            int fd = open(DP_AUDIO_FLAG, O_CREAT | O_EXCL | O_WRONLY, 0644);
            if (fd >= 0) close(fd);
        }
    } else if (row == 17) {
        dp_hz_cycle();   /* the DP picture goes away for 2-4 s while the host re-reads the EDID */
    } else if (row == 19) {
        hw_depth3d_cycle();
    } else if (row == 20) {
        hw_depthmodel_cycle();
    } else if (row == 22) {
        char v[8];
        snprintf(v, sizeof(v), "%d", (sharp_get() + 1) % 5);
        conf_set("dp_sharp", v);
    } else if (row == 23) {
        temp_limit_cycle();
    } else if (row == 24) {
        toggle_key("pixel_shift", 0);
    } else if (row == 25) {
        toggle_key("dp_6dof", 0);   /* anchored screen follows the head's position (dpgdc + sixd) */
    } else if (row == 26) {
        char v[8];
        snprintf(v, sizeof(v), "%d", (night_get() + 1) % 5);
        conf_set("night_filter", v);
    } else if (row == 27) {
        mini_cycle();
    } else if (row == 28) {
        wide_cycle();
    } else if (row == 29) {
        toggle_key("lying_mode", 1);
    } else if (row == 30) {
        char v[8];
        snprintf(v, sizeof(v), "%d", (center_get() + 1) % 3);
        conf_set("auto_center", v);
    }
}

#include "menu_pages.h"

static const char *item_label(int id) {
    static const char *const k[31] = {
        "Brightness", "Lens Dimming", "Global Volume", "Pilot Autostart", "DP at Boot", "3DoF Mode",
        "Follow Smooth", "Screen Distance", "Display Profile", "HDR Boost", "Auto Brightness", "Color Tone",
        "USB Tunnel", "Internet via Tunnel", "+/- Keys", "SBS / TAB", "SBS Depth", "DP Refresh",
        "Spatial Audio", "2D to 3D", "Depth Model", "3D Tuning", "DP Sharpness", "CPU Temp / Limit",
        "Pixel Shift", "Head Position", "Night Filter", "Mini Screen", "Wide Screen", "Lying Mode", "Auto Center"};
    return id >= 0 && id < 31 ? k[id] : "?";
}

static int item_value(int id, char *o, size_t n) {
    static const char *const prof[6] = {"OFF", "WORK", "READING", "E-INK", "CINEMA", "GAMING"};
    const char *t = "?";
    int i;
    double v;
    switch (id) {
    case 0: i = g_hw.brightness * 100 / 500; snprintf(o, n, "%d%%", i); return clamp_int(i, 0, 100);
    case 1: i = ec_index_of(g_hw.dimming); snprintf(o, n, "%s", k_ec_names[i]); return i * 100 / (EC_LEVEL_COUNT - 1);
    case 2: i = g_hw.volume * 100 / 1000; snprintf(o, n, "%d%%", i); return clamp_int(i, 0, 100);
    case 6: v = conf_get("follow_tau", 1.2); snprintf(o, n, "%.1f s", v);
            return clamp_int((int)((v - TAU_MIN) * 100 / (TAU_MAX - TAU_MIN) + 0.5), 0, 100);
    case 7: v = conf_get("dp_distance_cm", 400) / 100.0; snprintf(o, n, "%.1f m", v);
            return clamp_int((int)((v - DIST_MIN) * 100 / (DIST_MAX - DIST_MIN) + 0.5), 0, 100);
    case 16: i = (int)conf_get("dp_3d_depth", 0); snprintf(o, n, "%+d px", i);
             return clamp_int((i + DEPTH_MAX) * 100 / (2 * DEPTH_MAX), 0, 100);
    case 17: dp_hz_label(o, n); return -1;
    case 23: temp_label(o, n); return -1;
    case 3: t = autostart_get() ? "ON" : "OFF"; break;
    case 4: t = conf_get("dp_at_boot", 0) != 0 ? "ON" : "OFF"; break;
    case 5: i = (int)conf_get("follow_mode", 1); t = i == 2 ? "ANCHOR" : i == 1 ? "FOLLOW" : "OFF"; break;
    case 8: i = (int)conf_get("dp_profile", 0); t = prof[i < 0 || i > 5 ? 0 : i]; break;
    case 9: t = conf_get("dp_hdr", 0) != 0 ? "ON" : "OFF"; break;
    case 10: t = g_hw.auto_brightness ? "ON" : "OFF"; break;
    case 11: i = (int)conf_get("color_tone", 0); t = k_tone_names[i < 0 || i > 2 ? 0 : i]; break;
    case 12: t = conf_get("usb_tunnel", 0) != 0 ? "ON" : "OFF"; break;
    case 13: t = conf_get("internet_tunnel", 0) != 0 ? "ON" : "OFF"; break;
    case 14: t = conf_get("dp_keys_zoom", 1) != 0 ? "ZOOM" : "VOLUME"; break;
    case 15: t = hw_dp3d_name(hw_dp3d_get()); break;
    case 18: t = access(DP_AUDIO_FLAG, F_OK) == 0 ? "VIRTUAL 7.1" : "STEREO"; break;
    case 19: t = hw_depth3d_name(hw_depth3d_get()); break;
    case 20: t = hw_depthmodel_name(hw_depthmodel_get()); break;
    case 21: t = ">"; break;
    case 22: t = k_sharp_names[sharp_get()]; break;
    case 24: t = conf_get("pixel_shift", 0) != 0 ? "ON" : "OFF"; break;
    case 25: t = conf_get("dp_6dof", 0) != 0 ? "ON" : "OFF"; break;
    case 26: t = k_night_names[night_get()]; break;
    case 27: t = k_mini_names[tmp_flag_get("/tmp/dp_mini", 2)]; break;
    case 28: t = k_wide_names[tmp_flag_get(WIDE_FLAG, 3)]; break;
    case 30: t = k_center_names[center_get()]; break;
    case 29: t = conf_get("lying_mode", 1) != 0 ? "AUTO" : "OFF"; break;
    }
    snprintf(o, n, "%s", t);
    return -1;
}

static void adjust_row(int row, int delta);
/* + / - */
static void pager_key(struct pager *p, int delta) {
    int id = pager_item(p, p->row);
    if (p->edit && id >= 0 && id < 100 && !ITEM_IS_SWITCH(id)) adjust_row(id, delta);
    else pager_move(p, -delta);
}
/* ALT / X; returns 1 = leave for the launcher */
static int pager_select(struct pager *p, struct osd *d, int kfd, int menu_key) {
    int id = pager_item(p, p->row);
    if (id == ITEM_EXIT) return 1;
    if (id == ITEM_BACK) pager_back(p);
    else if (id >= 100) { p->page = id - 100; p->row = 0; }
    else if (id == 21) depth_tune(d, kfd, menu_key);
    else if (ITEM_IS_SWITCH(id)) row_toggle(id);
    else p->edit = !p->edit;
    return 0;
}

static void adjust_row(int row, int delta) {
    if (row == 0) {
        g_hw.brightness = clamp_int(g_hw.brightness + delta * 50, 0, 500);
        g_als_target = g_hw.brightness;
        g_als_manual_until = hw_now_ms() + ALS_MANUAL_PAUSE_MS;
        hw_set_brightness(g_hw.brightness);
    } else if (row == 1) {
        int idx = clamp_int(ec_index_of(g_hw.dimming) + delta, 0, EC_LEVEL_COUNT - 1);
        g_hw.dimming = k_ec_levels[idx];
        g_als_ec_target = g_hw.dimming;
        g_als_manual_until = hw_now_ms() + ALS_MANUAL_PAUSE_MS;
        lens_apply(1);
    } else if (row == 2) {
        g_hw.volume = clamp_int(g_hw.volume + delta * 100, 0, 1000);
        hw_set_volume(g_hw.volume);
    } else if (row == 6) {
        double tau = conf_get("follow_tau", 1.2) + delta * 0.1;
        if (tau < TAU_MIN) tau = TAU_MIN;
        if (tau > TAU_MAX) tau = TAU_MAX;
        char v[16];
        snprintf(v, sizeof(v), "%.1f", tau);
        conf_set("follow_tau", v);
    } else if (row == 7) {
        int cm = (int)conf_get("dp_distance_cm", 400) + delta * 10;
        if (cm < DIST_MIN * 100) cm = (int)(DIST_MIN * 100);
        if (cm > DIST_MAX * 100) cm = (int)(DIST_MAX * 100);
        char v[16];
        snprintf(v, sizeof(v), "%d", cm);
        conf_set("dp_distance_cm", v);
    } else if (row == 16) {
        /* 3D Depth: + pushes the whole 3D scene further away, - brings it closer */
        int px = (int)conf_get("dp_3d_depth", 0) + delta * DEPTH_STEP;
        if (px < -DEPTH_MAX) px = -DEPTH_MAX;
        if (px > DEPTH_MAX) px = DEPTH_MAX;
        char v[16];
        snprintf(v, sizeof(v), "%d", px);
        conf_set("dp_3d_depth", v);
    } else if (ROW_IS_SWITCH(row)) {
        row_toggle(row);
    }
}

void settings_screen(struct osd *d, int kfd, int menu_key) {
    if (!g_als_have_sample) hw_load();
    struct pager pg = {.title = "Settings", .pages = k_set_pages, .n = PAGE_COUNT(k_set_pages), .page = -1};
    int dirty = 1;
    struct menu_buttons buttons = {0};
    int64_t last_input = hw_now_ms(), temp_at = 0;
    int temp_seen = -1;
    struct input_event stale;
    while (read(kfd, &stale, sizeof stale) == (ssize_t)sizeof stale) {}
    for (;;) {
        if (dirty) {
            osd_fill(d, 0, 0, d->width, d->height, 4);
            draw_pager(d, &pg);
            osd_present(d);
            dirty = 0;
        }
        struct pollfd p = {.fd = kfd, .events = POLLIN};
        int ready = poll(&p, 1, 60);
        int64_t now = hw_now_ms();
        if (now >= temp_at) { int t = temp_now(); temp_at = now + 3000; if (t != temp_seen) { temp_seen = t; dirty = 1; } }
        if (ready < 0 || (p.revents & (POLLERR | POLLNVAL | POLLHUP)) ||
            now - last_input >= MENU_IDLE_MS) break;
        enum menu_press press = PRESS_NONE;
        if (ready > 0) {
            struct input_event ev;
            while (read(kfd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
                if (ev.type != EV_KEY || ev.value == 2) continue;
                last_input = hw_now_ms();
                press = menu_button(&buttons, menu_key, ev.code, ev.value, last_input);
                if (press != PRESS_NONE) break;
                if (ev.code == KEY_CODE_UP && ev.value == 1) {
                    pager_key(&pg, +1);
                    dirty = 1;
                } else if (ev.code == KEY_CODE_DOWN && ev.value == 1) {
                    pager_key(&pg, -1);
                    dirty = 1;
                }
            }
        }

        if (press == PRESS_NONE) press = menu_tick(&buttons, hw_now_ms());
        if (press == PRESS_BACK) {
            if (pager_back(&pg)) break;
            memset(&buttons, 0, sizeof buttons);   /* a key still held must not go up twice */
            dirty = 1;
        }
        if (press == PRESS_SELECT) {
            pager_select(&pg, d, kfd, menu_key);
            last_input = hw_now_ms();
            dirty = 1;
        }
    }
    hw_save();
}

/* ----------------------------------------------------- DP overlay quick menu */

#include "../dp/depth_controls.h"

/* Publish all tuning values in one rename. Avoid global sync on each key. */
static int save_depth_controls(const int *v) {
    FILE *in = fopen(LAUNCHER_CONF, "r");
    if (!in) return -1;
    const char *tmp = LAUNCHER_CONF ".tune";
    FILE *out = fopen(tmp, "w");
    if (!out) { fclose(in); return -1; }
    char line[400];
    int ok = 1;
    while (fgets(line, sizeof line, in)) {
        int keep = 1;
        for (int i=0;i<DC_COUNT;i++) {
            size_t n = strlen(depth_ctl[i].key);
            if (!strncmp(line, depth_ctl[i].key, n) && line[n]=='=') keep = 0;
        }
        if (keep && fputs(line, out)<0) ok = 0;
    }
    if (ferror(in)) ok = 0;
    fclose(in);
    for (int i=0;i<DC_COUNT;i++)
        if (fprintf(out, "%s=%d\n", depth_ctl[i].key, v[i]) < 0) ok = 0;
    if (fclose(out)) ok = 0;
    if (ok && !rename(tmp, LAUNCHER_CONF)) return 0;
    unlink(tmp);
    return -1;
}

static void depth_tune(struct osd *d, int fd, int alt) {
    int v[DC_COUNT];
    for (int i=0;i<DC_COUNT;i++)
        v[i]=depth_bound(i, (int)conf_get(depth_ctl[i].key, depth_ctl[i].def));
    enum { RESET=DC_COUNT, BACK, ROWS };
    int row=0, edit=0, dirty=1, failed=0;
    int64_t last=hw_now_ms();
    struct menu_buttons b={0};
    for (;;) {
        if (dirty) {
            osd_clear_alpha(d);
            int x=(d->width-756)/2, y=(d->height-554)/2;
            osd_fill(d,x,y,756,554,10);
            osd_text(d,x+24,y+18,"3D TUNING",3,24);
            const char *state = !d->compositor && hw_dp3d_get() ? "SBS / TAB ACTIVE" :
                                hw_depth3d_get() ? hw_depth3d_name(hw_depth3d_get()) : "2D TO 3D OFF";
            osd_text(d,x+432,y+21,state,2,20);
            for (int i=0;i<ROWS;i++) {
                int top=y+64+i*43;
                if (row==i) osd_box(d,x+12,top,732,38,34,edit?94:60,edit?132:80);
                osd_text(d,x+26,top+10,i==RESET?"Reset tuning":i==BACK?"Back":depth_ctl[i].label,2,20);
                if (i>=DC_COUNT) continue;
                const struct depth_control *c=&depth_ctl[i];
                char text[24];
                if (i==DC_FILTER) snprintf(text,sizeof text,"%s",v[i]==3?"CINEMA":v[i]==2?"NATURAL":"STANDARD");
                else if (i==DC_INVERT) snprintf(text,sizeof text,"%s",v[i]?"ON":"OFF");
                else {
                    draw_bar(d,x+310,top+8,236,22,100*(v[i]-c->lo)/(c->hi-c->lo),edit && i==row);
                    snprintf(text,sizeof text,"%d%s",v[i],c->unit);
                }
                osd_text(d,x+582,top+10,text,2,12);
            }
            osd_text(d,x+24,y+514,failed?"Save failed":edit?"+/- adjust   X done   2xALT back":"+/- select   X edit   2xALT back",2,42);
            if (osd_present(d)) return;
            dirty=0;
        }
        struct pollfd p={.fd=fd,.events=POLLIN};
        int rc=poll(&p,1,60);
        if (rc<0 || (p.revents & (POLLERR|POLLNVAL|POLLHUP)) || hw_now_ms()-last>=MENU_IDLE_MS) return;
        struct input_event ev;
        enum menu_press press=PRESS_NONE;
        int changed=0;
        while (rc>0 && read(fd,&ev,sizeof ev)==(ssize_t)sizeof ev) {
            if (ev.type!=EV_KEY || ev.value==2) continue;
            last=hw_now_ms();
            press=menu_button(&b,alt,ev.code,ev.value,last);
            if (press!=PRESS_NONE) break;
            if (ev.value && (ev.code==KEY_CODE_UP || ev.code==KEY_CODE_DOWN)) {
                int delta=ev.code==KEY_CODE_UP ? 1 : -1;
                if (edit) { v[row]=depth_bound(row,v[row]+delta*depth_ctl[row].step); changed=1; }
                else row=(row+ROWS-delta)%ROWS;
                dirty=1;
            }
        }
        if (press==PRESS_NONE) press=menu_tick(&b,hw_now_ms());
        if (press==PRESS_BACK) return;
        if (press==PRESS_SELECT) {
            if (row==BACK) return;
            if (row==RESET) {
                for (int i=0;i<DC_COUNT;i++) v[i]=depth_ctl[i].def;
                changed=1;
            } else if (row==DC_FILTER || row==DC_INVERT) { v[row]=v[row]>=depth_ctl[row].hi?depth_ctl[row].lo:v[row]+1; changed=1; }
            else edit=!edit;
            dirty=1;
        }
        if (changed) failed=save_depth_controls(v)!=0;
    }
}

int dp_menu_screen(int kfd, int menu_key) {
    struct input_event stale;
    while (read(kfd, &stale, sizeof stale) == (ssize_t)sizeof stale) {}
    struct osd d;
    int saved_comp = osd_use_compositor;
    osd_use_compositor = 0; /* hardware ARGB8888 OSD overlay on top of live DP */
    int rc = osd_open_dp(&d);
    if (rc) { osd_close(&d); rc = osd_open(&d, 0); }
    osd_use_compositor = saved_comp;
    if (rc != 0) return 0;

    if (!g_als_have_sample) hw_load();
    keys_grab(kfd);
    int dirty = 1, want_launcher = 0;
    struct pager pg = {.title = "DP Menu", .pages = k_dp_pages, .n = PAGE_COUNT(k_dp_pages), .has_exit = 1, .page = -1};
    int64_t alt_down_at = 0, mode_down_at = 0, alt_deadline = 0;
    int alt_taps = 0;
    int64_t last_input = hw_now_ms(), temp_at = 0;
    int temp_seen = -1;
    int exit_hold = 0;

    for (;;) {
        if (dirty) {
            osd_clear_alpha(&d);
            draw_pager(&d, &pg);
            if (osd_present(&d)) break;
            dirty = 0;
        }
        struct pollfd p = {.fd = kfd, .events = POLLIN};
        int ready = poll(&p, 1, 60);
        int64_t now = hw_now_ms();
        if (now >= temp_at) { int t = temp_now(); temp_at = now + 3000; if (t != temp_seen) { temp_seen = t; dirty = 1; } }
        if (now - last_input >= MENU_IDLE_MS || ready < 0 ||
            (p.revents & (POLLERR | POLLHUP | POLLNVAL))) break;

        if (ready > 0) {
            struct input_event ev;
            while (read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type != EV_KEY) continue;
                if (ev.value == 1 || ev.value == 0) last_input = hw_now_ms();
                if (ev.code == KEY_CODE_MODE) {
                    if (ev.value == 1) mode_down_at = hw_now_ms();
                    else if (ev.value == 0) {
                        if (mode_down_at && hw_now_ms() - mode_down_at >= 900) goto done;
                        if (mode_down_at) {
                            if (pager_select(&pg, &d, kfd, menu_key)) { want_launcher = 1; goto done; }
                            last_input = hw_now_ms();
                            dirty = 1;
                        }
                        mode_down_at = 0;
                    }
                } else if (ev.code == menu_key) {
                    if (ev.value == 1) {
                        if (alt_taps && hw_now_ms() <= alt_deadline) alt_taps = 2;
                        alt_down_at = hw_now_ms();
                    }
                    else if (ev.value == 0) {
                        if (alt_down_at == 0) continue;
                        alt_down_at = 0;
                        alt_taps++;
                        alt_deadline = hw_now_ms() + MENU_DOUBLE_MS;
                    }
                } else if (ev.code == KEY_CODE_UP && ev.value == 1) {
                    pager_key(&pg, +1);
                    dirty = 1;
                } else if (ev.code == KEY_CODE_DOWN && ev.value == 1) {
                    pager_key(&pg, -1);
                    dirty = 1;
                }
            }
        }

        now = hw_now_ms();
        if (mode_down_at && now - mode_down_at >= 900) { exit_hold = 1; break; }
        if (alt_down_at && now - alt_down_at >= 900) break;
        if (alt_taps > 0 && (now >= alt_deadline || alt_taps >= 2)) {
            int taps = alt_taps;
            alt_taps = 0;
            if (taps >= 2) { if (pager_back(&pg)) break; }
            else if (pager_select(&pg, &d, kfd, menu_key)) { want_launcher = 1; break; }
            last_input = hw_now_ms();
            dirty = 1;
        }
    }

done:
    hw_save();
    osd_close(&d);
    /* Drain the held X release before returning to the gesture recognizer. */
    if (exit_hold) {
        int64_t until = hw_now_ms() + 1200;
        while (keys_is_down(kfd, KEY_CODE_MODE) == 1 && hw_now_ms() < until) usleep(10000);
    }
    keys_ungrab(kfd);
    printf("dp menu: closed launcher=%d\n", want_launcher);
    fflush(stdout);
    return want_launcher;
}
