#include "menu_buttons.h"
/* xreal_launcher - gesture-driven app launcher for the XREAL One Pro.
 *
 * Runs as a daemon (started from the boot hook). It watches the temple button
 * through EVIOCGKEY, so it works even while another process (the player) holds
 * EVIOCGRAB on /dev/input/event0:
 *
 *   4 clicks on the center button      -> open the app menu
 *   hold X or ALT for 3 s              -> sync + reboot the glasses
 *
 * Inside the menu the device is grabbed exclusively, so Pilot and other apps do
 * not see the navigation presses: "+"/"-" move the cursor, the center button
 * runs the entry, holding it (or the ALT button) closes the menu.
 *
 * The app list is produced by /usrdata/opt/lib/scan_apps.sh into
 * /usrdata/opt/var/menu.list and re-read every time the menu opens. */

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "keys.h"
#include "link_request.h"
#include "menu.h"
#include "osd.h"
#include "keyboard.h"
#include "portal.h"
#include "stream.h"
#include "hw.h"

#define CONF_PATH "/usrdata/xreal_launcher.conf"
#define MENU_LIST "/usrdata/opt/var/menu.list"
#define KB_REQ "/usrdata/opt/var/kb.req"
#define MENU_MARK "/tmp/menu.open"
#define SCAN_SCRIPT "/usrdata/opt/lib/scan_apps.sh"
#define BUILD_TAG "dp-host 2026-12-14 hpd"
#define LOG_PATH "/tmp/launcher.log"  /* RAM only: /tmp is tmpfs, the eMMC stays idle */
#define PLAYER_BIN "/usrdata/opt/packages/player/xreal_miniplay"
#define PLAYER_ENV "LD_LIBRARY_PATH=/lib:/usr/lib:/usrdata/pilot/bin"
#define BROWSER_SCRIPT "/usrdata/opt/bin/portal-browser.sh"
#define FILES_SCRIPT   "/usrdata/opt/bin/files.sh"

struct config {
    int clicks_menu;
    int clicks_reboot;
    int clicks_airmouse;
    int settle_ms;
    int pause_pilot;
    int auto_unload_no_dp;
    int rgb565;
    int window_percent;
    int gesture_key;
    int menu_key;
    int pilot_autostart;
    int menu_lock;
    int dp_at_boot;
    int clicks_menu_dp;
    int dp_link_off;
};

static struct config g_cfg = {
    .clicks_menu = 3, .clicks_airmouse = 5, .settle_ms = 900,
    .pause_pilot = 1, .auto_unload_no_dp = 0, .rgb565 = 1, .window_percent = 50,
    .gesture_key = 373,   /* center button opens the menu */
    .menu_key = 431,      /* inside the menu: 1 tap = OK, 2 taps = close */
    .pilot_autostart = 1, /* 1 = Pilot boots and runs the usual way. 0 = Pilot is only
                           * used to bring the display up: the menu then opens by
                           * itself and Pilot is released (see main loop) */
    .menu_lock = 0,       /* 1 = once opened, menu cannot be closed and auto-reopens */
    .dp_at_boot = 0,      /* Pilot-free mode: show the DP input (dpgdc) after boot */
    .clicks_menu_dp = 3,  /* Pilot-free mode: X clicks that open the menu over DP */
    .dp_link_off = 1,     /* Pilot-free mode: drop HPD while the menu/portal is up */
};

static volatile sig_atomic_t g_stop = 0;
static int64_t g_next_kb_check = 0;
static int g_pilot_unloaded = 0;
static int g_menu_lock = 0;      /* pilot_autostart=0: the menu cannot be closed */
static int g_no_dp_mode = 0;
/* Pilot-free host (pilot_autostart=0, booted with /etc/services/pilot/down): dpgdc owns
 * the display and shows the DP input with the stock 3DoF; /tmp/dp.mode on|off pauses it */
static int g_dp_host = 0;
static int g_dp_on = 0;          /* DP wanted while no menu/app is on screen */
#define PILOT_DOWN_FLAG "/etc/services/pilot/down"
#define DP_MODE_PATH "/tmp/dp.mode"

#define PILOT_SV_CTL "/etc/services/pilot/supervise/control"
#define PILOT_OFF_MARK "/tmp/pilot-off"
#define DP_FPS_PATH "/sys/devices/platform/soc/a0a0000.dp/dprx_video_attrs/fps"
#define DP_CLK_PATH "/sys/kernel/debug/clk/cgu_dp_vid_clk/clk_enable_count"
#define DP_HPD_PATH "/sys/devices/platform/soc/a0a0000.dp/dprx_config_attrs/hpd"
#define DP_FPS_MASK "/tmp/xr-dp-fps.0"
#define DP_FPS_HOLD "/tmp/dp-fps.hold"     /* read by xreal_fpsguard */

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void log_msg(const char *fmt, ...) {
    int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    char line[400];
    int len = snprintf(line, sizeof(line), "%lld launcher: ", (long long)(now_ms() / 1000));
    if (len <= 0) { close(fd); return; }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line + len, sizeof(line) - (size_t)len - 2, fmt, ap);
    va_end(ap);
    if (n > 0) len += n;
    if (len < (int)sizeof(line) - 2) {
        line[len++] = '\n';
        line[len] = '\0';
        ssize_t wr = write(fd, line, (size_t)len);
        (void)wr;
    }
    close(fd);
}

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static pid_t find_pilot(void) {
    DIR *dir = opendir("/proc");
    if (!dir) return -1;
    pid_t found = -1;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] < '1' || de->d_name[0] > '9') continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%.20s/stat", de->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        char buf[128];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) continue;
        buf[n] = '\0';
        char *lp = strchr(buf, '(');
        char *rp = strrchr(buf, ')');
        if (!lp || !rp || rp <= lp) continue;
        if ((size_t)(rp - lp - 1) == 5 && !strncmp(lp + 1, "pilot", 5)) {
            char state = (rp[1] == ' ') ? rp[2] : '\0';
            if (state != 'Z' && state != 'X') {
                found = (pid_t)strtol(de->d_name, NULL, 10);
                break;
            }
        }
    }
    closedir(dir);
    return found;
}

static void request_transport(enum link_choice choice) {
    if (!g_dp_host) return;
    if (link_request(choice) != 0)
        log_msg("link: cannot publish request");
    else
        log_msg("link: requested %s (hardware unchanged)", choice == LINK_DP ? "DP" : "portal");
}

static void dp_show(int on) {
    if (!g_dp_host) return;
    int fd = open(DP_MODE_PATH ".new", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    const char *v = on ? "on\n" : "off\n";
    if (write(fd, v, strlen(v)) < 0) { /* best effort */ }
    close(fd);
    rename(DP_MODE_PATH ".new", DP_MODE_PATH);
    log_msg("dp: %s", on ? "on" : "off (paused)");
}

static int pilot_sv_send(const char *cmd) {
    int fd = open(PILOT_SV_CTL, O_WRONLY | O_NONBLOCK);
    if (fd < 0) return -1;
    ssize_t n = write(fd, cmd, strlen(cmd));
    close(fd);
    return n == (ssize_t)strlen(cmd) ? 0 : -1;
}

/* Reading the fps register with the video clock stopped hangs the SoC (dw_wdt then resets
 * the glasses). xreal_fpsguard normally masks the attribute so this read is a plain file,
 * but the guard is a RAM-only daemon: check the clock as well, so the launcher stays safe
 * when the mask is missing (before S42, or if the guard died). */
static int dp_fps_active(void) {
    int cfd = open(DP_CLK_PATH, O_RDONLY);
    if (cfd >= 0) {
        char clk[16] = {0};
        ssize_t cn = read(cfd, clk, sizeof(clk) - 1);
        close(cfd);
        if (cn <= 0 || strtol(clk, NULL, 10) <= 0) return 0;
    }
    int fd = open(DP_FPS_PATH, O_RDONLY);
    if (fd < 0) return 0;
    char buf[16] = {0};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return (n > 0 && strtol(buf, NULL, 10) > 0) ? 1 : 0;
}

/* DP link off while the portal is up. Writing 0 to the receiver's hpd tells the
 * host the display is gone: it stops the video and the receiver's video clock
 * (cgu_dp_vid_clk) stops; the alt mode, USB2 and the menu stay as they are.
 * hpd=1 brings the picture back in ~2 s without a reboot (Mac, 2026-12-14).
 * While hpd is low the fps attribute is covered with a 0 file: fps_show reads
 * the receiver registers directly and that must not happen with the clock off
 * (cpufreqd and this launcher poll it). */
static int g_dp_link_down = 0;

static int dp_fps_masked(void) {
    FILE *f = fopen("/proc/mounts", "r");
    if (!f) return 0;
    char line[512];
    int hit = 0;
    while (fgets(line, sizeof(line), f))
        if (strstr(line, " " DP_FPS_PATH " ")) { hit = 1; break; }
    fclose(f);
    return hit;
}

static int write_str(const char *path, const char *v) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    ssize_t n = write(fd, v, strlen(v));
    close(fd);
    return n == (ssize_t)strlen(v) ? 0 : -1;
}

/* xreal_fpsguard keeps a RAM file bound over the fps attribute for the whole boot and
 * publishes the real value only while the video clock runs; while it owns the attribute,
 * "link down" is a hold file instead of our own temporary mask. */
static int fps_guard_running(void) {
    return access("/tmp/xr-dp-fps", F_OK) == 0 && dp_fps_masked();
}

static void dp_link_down(void) {
    if (!g_dp_host || !g_cfg.dp_link_off || g_dp_link_down) return;
    if (fps_guard_running()) {
        int hf = open(DP_FPS_HOLD, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (hf >= 0) close(hf);
    } else if (!dp_fps_masked()) {
        int fd = open(DP_FPS_MASK, O_WRONLY | O_CREAT | O_TRUNC, 0444);
        if (fd < 0 || write(fd, "0\n", 2) != 2) {
            if (fd >= 0) close(fd);
            log_msg("dp link: cannot create %s, link left up", DP_FPS_MASK);
            return;
        }
        close(fd);
        if (mount(DP_FPS_MASK, DP_FPS_PATH, NULL, MS_BIND, NULL) != 0) {
            log_msg("dp link: fps mask failed (%s), link left up", strerror(errno));
            return;
        }
    }
    if (write_str(DP_HPD_PATH, "0") != 0) {
        log_msg("dp link: hpd=0 failed (%s)", strerror(errno));
        unlink(DP_FPS_HOLD);
        umount(DP_FPS_PATH);
        return;
    }
    g_dp_link_down = 1;
    log_msg("dp link: off (hpd=0) for the portal");
}

/* Raise hpd and wait for the host's picture; returns 1 when fps > 0. */
static int dp_link_up(int wait_ms) {
    if (!g_dp_host) return dp_fps_active();
    if (g_dp_link_down || access(DP_FPS_HOLD, F_OK) == 0 || (!fps_guard_running() && dp_fps_masked())) {
        int64_t t0 = now_ms();
        int guard = fps_guard_running();
        if (write_str(DP_HPD_PATH, "1") != 0)
            log_msg("dp link: hpd=1 failed (%s)", strerror(errno));
        usleep(300000);   /* video clock is back right after the edge */
        if (guard) {
            unlink(DP_FPS_HOLD);   /* the guard republishes within a tick */
        } else {
            while (dp_fps_masked() && umount(DP_FPS_PATH) == 0) {}
            unlink(DP_FPS_MASK);
        }
        g_dp_link_down = 0;
        while (!dp_fps_active() && now_ms() - t0 < wait_ms) usleep(100000);
        log_msg("dp link: on (hpd=1), fps %s after %lld ms", dp_fps_active() ? "up" : "absent",
                (long long)(now_ms() - t0));
    }
    return dp_fps_active();
}

static void resume_pilot(void) {
    if (!g_pilot_unloaded) return;
    if (g_no_dp_mode) {
        log_msg("pilot reload skipped (no-DP host mode)");
        return;
    }
    g_pilot_unloaded = 0;
    if (access(PILOT_OFF_MARK, F_OK) == 0) {
        log_msg("pilot reload skipped (%s present)", PILOT_OFF_MARK);
        return;
    }
    if (pilot_sv_send("o") == 0) {
        log_msg("reloaded pilot (sv once)");
    } else {
        log_msg("failed to reload pilot via %s", PILOT_SV_CTL);
    }
}

static void pause_pilot(void) {
    if (!g_cfg.pause_pilot) return;
    pid_t pid = find_pilot();
    if (pid <= 0) return;
    int64_t t0 = now_ms();
    /* Clean runit unload: want down + SIGTERM, then SIGKILL after 800 ms if still alive. */
    if (pilot_sv_send("d") == 0) {
        for (int i = 0; i < 16; i++) {
            usleep(50000);
            if (find_pilot() <= 0) break;
        }
        if (find_pilot() > 0) {
            pilot_sv_send("dk");
            for (int i = 0; i < 20; i++) {
                usleep(50000);
                if (find_pilot() <= 0) break;
            }
        }
    } else {
        kill(pid, SIGTERM);
        usleep(300000);
        if (find_pilot() > 0) kill(pid, SIGKILL);
    }
    g_pilot_unloaded = 1;
    log_msg("unloaded pilot (was pid %d, took %lld ms)", (int)pid, (long long)(now_ms() - t0));
    hw_lens_reset_flags();
    hw_apply_active();
}

static void load_config(void) {
    FILE *f = fopen(CONF_PATH, "r");
    if (!f) return;
    char line[200];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        int value = (int)strtol(eq + 1, NULL, 10);
        if (!strcmp(line, "clicks_menu") && value >= 2) g_cfg.clicks_menu = value;
        else if (!strcmp(line, "clicks_reboot") && value >= 3) g_cfg.clicks_reboot = value;
        else if (!strcmp(line, "clicks_airmouse") && value >= 3) g_cfg.clicks_airmouse = value;
        else if ((!strcmp(line, "settle_ms") || !strcmp(line, "tap_gap_ms") || !strcmp(line, "tap_window_ms")) && value >= 300)
            g_cfg.settle_ms = value;
        else if (!strcmp(line, "pause_pilot")) g_cfg.pause_pilot = value ? 1 : 0;
        else if (!strcmp(line, "auto_unload_no_dp")) g_cfg.auto_unload_no_dp = value ? 1 : 0;
        else if (!strcmp(line, "rgb565")) g_cfg.rgb565 = value ? 1 : 0;
        else if (!strcmp(line, "window_percent") && value >= 30 && value <= 100) g_cfg.window_percent = value;
        else if (!strcmp(line, "gesture_key") && value > 0) g_cfg.gesture_key = value;
        else if (!strcmp(line, "menu_key") && value > 0) g_cfg.menu_key = value;
        else if (!strcmp(line, "pilot_autostart")) g_cfg.pilot_autostart = value ? 1 : 0;
        else if (!strcmp(line, "menu_lock")) g_cfg.menu_lock = value ? 1 : 0;
        else if (!strcmp(line, "dp_at_boot")) g_cfg.dp_at_boot = value ? 1 : 0;
        else if (!strcmp(line, "dp_link_off")) g_cfg.dp_link_off = value ? 1 : 0;
        else if (!strcmp(line, "clicks_menu_dp") && value >= 2) g_cfg.clicks_menu_dp = value;
    }
    fclose(f);
}

static int wait_for_child(pid_t pid, int *status) {
    for (;;) {
        pid_t result = waitpid(pid, status, 0);
        if (result == pid) return 0;
        if (result < 0 && errno == EINTR) continue;
        return -1;
    }
}

static int run_scan(void) {
    pid_t pid = fork();
    if (pid == 0) {
        execl("/bin/sh", "sh", SCAN_SCRIPT, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) return -1;
    int status = 0;
    if (wait_for_child(pid, &status) != 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* ---------------------------------------------------------------- drawing */

static void draw_screen(struct osd *d, const struct app_entry *apps, int count, int cursor) {
    int w = d->width, h = d->height;
    /* The OSD layer has no alpha: everything outside the window is black, so the
     * menu is a centred window instead of a full-screen layout. */
    osd_fill(d, 0, 0, w, h, 4);

    int pw = w * g_cfg.window_percent / 100;
    int ph = h * g_cfg.window_percent / 100;
    int px = (w - pw) / 2, py = (h - ph) / 2;

    osd_fill(d, px - 6, py - 6, pw + 12, ph + 12, 70);   /* border */
    osd_fill(d, px, py, pw, ph, 18);                      /* body */

    int title_h = ph / 10;
    int footer_h = ph / 12;
    osd_fill(d, px, py, pw, title_h, 34);
    osd_text(d, px + pw / 24, py + (title_h - 24) / 2, "XREAL LAUNCHER", 3, 24);

    char counter[32];
    snprintf(counter, sizeof(counter), "%d", count);
    osd_text(d, px + pw - pw / 24 - (int)strlen(counter) * 18, py + (title_h - 16) / 2, counter, 2, 8);

    int rows_top = py + title_h + 8;
    int rows_h = ph - title_h - footer_h - 16;
    int row_h = 58;
    if (row_h > rows_h / 3) row_h = rows_h / 3;
    if (row_h < 24) row_h = 24;
    int max_rows = rows_h / row_h;
    if (max_rows < 1) max_rows = 1;

    if (count == 0) {
        osd_text(d, px + pw / 16, rows_top + 8, "NO APPS", 3, 16);
        osd_text(d, px + pw / 16, rows_top + 60, "/usrdata/opt/apps", 2, 32);
    } else {
        int first = 0;
        if (cursor >= max_rows) first = cursor - max_rows + 1;
        for (int i = 0; i < max_rows && first + i < count; i++) {
            int index = first + i;
            int y = rows_top + i * row_h;
            if (index == cursor) osd_fill(d, px + 12, y, pw - 24, row_h - 4, 64);
            osd_text(d, px + pw / 16, y + (row_h - 16) / 2, apps[index].name, 2, 34);
            if (apps[index].kind[0]) {
                osd_text(d, px + pw - pw / 16 - (int)strlen(apps[index].kind) * 18,
                         y + (row_h - 16) / 2, apps[index].kind, 2, 16);
            }
        }
    }

    osd_fill(d, px, py + ph - footer_h, pw, footer_h, 34);
    osd_text(d, px + pw / 24, py + ph - footer_h + (footer_h - 16) / 2,
             g_menu_lock ? "+/- select   ALT/X=OK   Hold X=reboot"
                         : "+/- select   ALT=OK   2xALT close", 2, 40);
}

/* -------------------------------------------------------------- launching */

/* Only one app at a time: the launcher waits for the app it started, so anything still running
 * from /usrdata/opt/packages when a new app starts is a leftover (a portal whose exit hung, a
 * player or a helper it left behind). It is closed first: SIGTERM, then SIGKILL after 3 s. */
static int find_leftover_apps(pid_t *pids, int max) {
    DIR *dir = opendir("/proc");
    if (!dir) return 0;
    int n = 0;
    struct dirent *e;
    while (n < max && (e = readdir(dir))) {
        pid_t pid = (pid_t)atoi(e->d_name);
        if (pid <= 1 || pid == getpid()) continue;
        char path[64], exe[256];
        snprintf(path, sizeof(path), "/proc/%d/exe", (int)pid);
        ssize_t len = readlink(path, exe, sizeof(exe) - 1);
        if (len <= 0) continue;
        exe[len] = '\0';
        if (!strncmp(exe, "/usrdata/opt/packages/", sizeof("/usrdata/opt/packages/") - 1) ||
            !strncmp(exe, "/usrdata/opt/apps/", sizeof("/usrdata/opt/apps/") - 1))
            pids[n++] = pid;
    }
    closedir(dir);
    return n;
}

static void close_leftover_apps(void) {
    pid_t pids[64];
    int n = find_leftover_apps(pids, 64);
    if (!n) return;
    log_msg("closing %d leftover app process(es)", n);
    for (int i = 0; i < n; i++) kill(pids[i], SIGTERM);
    for (int t = 0; t < 30 && find_leftover_apps(pids, 64); t++) usleep(100000);
    n = find_leftover_apps(pids, 64);
    for (int i = 0; i < n; i++) kill(pids[i], SIGKILL);
    for (int t = 0; n > 0 && t < 10; t++) {
        usleep(100000);
        n = find_leftover_apps(pids, 64);
    }
    if (n) log_msg("%d leftover app process(es) did not exit after SIGKILL", n);
}

static void mark_menu_open(void) {
    int mark = open(MENU_MARK, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (mark >= 0) {
        char pidbuf[16];
        int len = snprintf(pidbuf, sizeof(pidbuf), "%d\n", (int)getpid());
        if (write(mark, pidbuf, (size_t)len) < 0) { /* optional marker */ }
        close(mark);
    }
}

#define MENU_QUIET_MS 600
static int64_t g_menu_quiet_until;   /* see menu_takes_key() */

static int reopen_menu(struct osd *display, int kfd, const char *id) {
    for (int attempt = 0; attempt < 20; attempt++) {
        if (osd_open(display, g_cfg.rgb565) == 0) {
            if (keys_grab(kfd) == 0) {
                /* The press that closed the app must not choose a menu entry. */
                struct input_event drain;
                while (read(kfd, &drain, sizeof(drain)) == (ssize_t)sizeof(drain)) {}
                g_menu_quiet_until = now_ms() + MENU_QUIET_MS;
                mark_menu_open();
                return 0;
            }
            osd_close(display);
        }
        usleep(150000);
    }
    log_msg("menu: reopen failed after %s (20 tries)", id);
    return -1;
}

static void set_compositor_preload(void) {
    if (!osd_use_compositor) return;
    const char *shim = "/usrdata/opt/lib/libxrealcomp.so";
    if (access(shim, R_OK) != 0) return;
    const char *cur = getenv("LD_PRELOAD");
    if (cur && *cur) {
        if (strstr(cur, "libxrealcomp.so")) return;
        char buf[1024];
        snprintf(buf, sizeof(buf), "%s:%s", shim, cur);
        setenv("LD_PRELOAD", buf, 1);
    } else {
        setenv("LD_PRELOAD", shim, 1);
    }
}

/* "Internet via Tunnel" (off by default): the app's internet TCP goes through the USB tunnel;
 * without a tunnel session libxtun.so connects the old way by itself. */
static void set_tunnel_preload(void) {
    if (!hw_internet_tunnel()) return;
    const char *lib = "/usrdata/opt/xbulk/libxtun.so";
    const char *cur = getenv("LD_PRELOAD");
    if (cur && strstr(cur, "libxtun.so")) return;
    char buf[1024];
    if (cur && *cur) snprintf(buf, sizeof(buf), "%s:%s", lib, cur);
    else snprintf(buf, sizeof(buf), "%s", lib);
    setenv("LD_PRELOAD", buf, 1);
}

static int launch_app(const struct app_entry *a) {
    close_leftover_apps();
    char args[sizeof(a->args)];
    snprintf(args, sizeof(args), "%s", a->args);

    char *argv[16];
    int argc = 0;
    argv[argc++] = (char *)a->exec;
    if (args[0]) {
        char *save = NULL;
        for (char *tok = strtok_r(args, " ", &save); tok && argc < 15; tok = strtok_r(NULL, " ", &save)) {
            argv[argc++] = tok;
        }
    }
    argv[argc] = NULL;

    pid_t pid = fork();
    if (pid == 0) {
        if (a->env[0]) {
            char env[sizeof(a->env)];
            snprintf(env, sizeof(env), "%s", a->env);
            char *esave = NULL;
            for (char *tok = strtok_r(env, " ", &esave); tok; tok = strtok_r(NULL, " ", &esave)) {
                char *eq = strchr(tok, '=');
                if (eq) {
                    *eq = '\0';
                    setenv(tok, eq + 1, 1);
                }
            }
        }
        if (strcmp(a->id, "airmouse") != 0) set_compositor_preload();
        set_tunnel_preload();
        execv(a->exec, argv);
        _exit(127);
    }
    if (pid < 0) return -1;
    log_msg("started %s", a->exec);
    int status = 0;
    /* Keep owning the lenses/brightness (and the camera ALS) while the app runs. */
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (r < 0) {
            if (errno == EINTR) continue;
            log_msg("waitpid failed for %s (errno=%d)", a->exec, errno);
            hw_lens_reset_flags();
            return -1;
        }
        hw_app_tick(now_ms(), g_pilot_unloaded);
        usleep(100000);
    }
    hw_lens_reset_flags();
    hw_proximity_tick(now_ms(), g_pilot_unloaded); /* peek flag gone -> lenses back now */
    log_msg("app finished status=%d", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return 0;
}

/* Runs what a portal card asked for and waits for it, so the menu comes back
 * when the video ends. */
/* Refresh the portal catalogue from its server (portal-sync.sh; for XREAL Cloud this also
 * wakes Android on the server) before the cards are drawn. Waits at most 2.5 s: a slow or
 * missing server must not hold the menu, the cards on disk are used then. */
#define PORTAL_SYNC "/usrdata/opt/bin/portal-sync.sh"
static void portal_sync(void) {
    if (access(PORTAL_SYNC, R_OK) != 0 || access("/usrdata/opt/var/portal/source.conf", R_OK) != 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        int null = open("/dev/null", O_WRONLY);
        if (null >= 0) { dup2(null, STDOUT_FILENO); dup2(null, STDERR_FILENO); }
        setpgid(0, 0);
        execl("/bin/sh", "sh", PORTAL_SYNC, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) return;
    int64_t until = now_ms() + 2500;
    int status = 0;
    for (;;) {
        pid_t result = waitpid(pid, &status, WNOHANG);
        if (result == pid) break;
        if (result < 0) {
            if (errno == EINTR) continue;
            log_msg("portal: sync waitpid failed (errno=%d)", errno);
            kill(-pid, SIGKILL);
            (void)wait_for_child(pid, &status);
            return;
        }
        if (now_ms() >= until) {
            kill(-pid, SIGKILL);
            (void)wait_for_child(pid, &status);
            log_msg("portal: sync took too long, using the cards on disk");
            return;
        }
        usleep(50000);
    }
    log_msg("portal: synced (status %d)", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
}

static void run_portal_action(const char *action) {
    const char *target = NULL;
    int mode = 0;   /* 0 video, 1 url, 2 app */
    if (!strncmp(action, "video:", 6)) { target = action + 6; mode = 0; }
    else if (!strncmp(action, "url:", 4)) { target = action + 4; mode = 1; }
    else if (!strncmp(action, "app:", 4)) { target = action + 4; mode = 2; }
    if (!target || !*target) return;

    log_msg("portal: %s %s", mode == 0 ? "video" : mode == 1 ? "url" : "app", target);
    close_leftover_apps();
    pid_t pid = fork();
    if (pid == 0) {
        set_compositor_preload();
        if (mode == 0) {
            setenv("LD_LIBRARY_PATH", "/lib:/usr/lib:/usrdata/pilot/bin", 1);
            execl(PLAYER_BIN, "xreal_miniplay", target, (char *)NULL);
        } else if (mode == 1) {
            execl("/bin/sh", "sh", BROWSER_SCRIPT, target, (char *)NULL);
        } else {
            /* cards.tsv can come from a server: an app: card may only name a script under
             * /usrdata/opt/bin with plain arguments, never a shell command line */
            if (strncmp(target, "/usrdata/opt/bin/", 17) || strpbrk(target, ";&|`$<>(){}\\\"'\n") ||
                strstr(target, "..")) {
                log_msg("portal: app action refused: %s", target);
                _exit(126);
            }
            execl("/bin/sh", "sh", "-c", target, (char *)NULL);
        }
        _exit(127);
    }
    if (pid > 0) {
        int status = 0;
        if (wait_for_child(pid, &status) != 0) {
            log_msg("portal: waitpid failed (errno=%d)", errno);
            return;
        }
        log_msg("portal: child finished status=%d", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }
}

/* ------------------------------------------------------------ status page */

enum menu_result { MENU_CLOSED = 0, MENU_RUN = 1 };

/* Runs a helper and returns its output. Used for builtin pages (exec = "@..."),
 * which are drawn by the launcher itself instead of handing the display over. */
static int run_capture(const char *path, const char *arg, char *out, size_t outsz) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[0]);
        close(fds[1]);
        execl("/bin/sh", "sh", path, arg, (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    if (pid < 0) {
        close(fds[0]);
        return -1;
    }
    size_t used = 0;
    while (used + 1 < outsz) {
        ssize_t n = read(fds[0], out + used, outsz - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
    }
    out[used] = '\0';
    close(fds[0]);
    int status = 0;
    if (wait_for_child(pid, &status) != 0) {
        log_msg("capture: waitpid failed for %s (errno=%d)", path, errno);
        return -1;
    }
    return 0;
}

static void draw_status(struct osd *d, const char *title, const char *text, const char *footer) {
    int w = d->width, h = d->height;
    osd_fill(d, 0, 0, w, h, 4);
    int pw = w * g_cfg.window_percent / 100;
    int ph = h * g_cfg.window_percent / 100;
    int px = (w - pw) / 2, py = (h - ph) / 2;

    osd_fill(d, px - 6, py - 6, pw + 12, ph + 12, 70);
    osd_fill(d, px, py, pw, ph, 18);

    int title_h = ph / 10;
    int footer_h = ph / 12;
    osd_fill(d, px, py, pw, title_h, 34);
    osd_text(d, px + pw / 24, py + (title_h - 24) / 2, title, 3, 24);

    int y = py + title_h + 20;
    const int line_h = 46;
    const char *line = text;
    while (line && *line && y + 16 < py + ph - footer_h) {
        const char *nl = strchr(line, '\n');
        int len = nl ? (int)(nl - line) : (int)strlen(line);
        if (len > 58) len = 58;
        char buf[64];
        if (len >= (int)sizeof(buf)) len = (int)sizeof(buf) - 1;
        memcpy(buf, line, (size_t)len);
        buf[len] = '\0';
        osd_text(d, px + pw / 16, y, buf, 2, 44);
        y += line_h;
        line = nl ? nl + 1 : NULL;
    }

    osd_fill(d, px, py + ph - footer_h, pw, footer_h, 34);
    osd_text(d, px + pw / 24, py + ph - footer_h + (footer_h - 16) / 2, footer, 2, 40);
}

/* Страница, содержимое которой отдаёт внешний скрипт: @net, @files.
 * helper вызывается с --status каждые 6 с; страница держит экран и кнопки
 * до 2xALT, поэтому сервер портала живёт ровно столько, сколько она открыта. */
static void page_screen(struct osd *d, int kfd, const char *helper, const char *title) {
    static char buf[1024];
    int taps = 0;
    int64_t deadline = 0;

    for (;;) {
        run_capture(helper, "--status", buf, sizeof(buf));
        if (buf[0] == '\0') snprintf(buf, sizeof(buf), "no answer");
        draw_status(d, title, buf, "ALT = check    2xALT = close");
        osd_present(d);

        int64_t mode_at = 0;
        int64_t until = now_ms() + 6000;   /* refresh on its own every 6 s */
        while (now_ms() < until || taps || mode_at) {
            struct pollfd p = {.fd = kfd, .events = POLLIN};
            if (poll(&p, 1, 100) > 0) {
                struct input_event ev;
                while (read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                    if (ev.type != EV_KEY) continue;
                    if (ev.code == KEY_CODE_MODE) {
                        if (ev.value == 1) mode_at = now_ms();
                        else if (ev.value == 0) { mode_at = 0; return; }
                    } else if (ev.code == g_cfg.menu_key) {
                        if (ev.value == 0) {
                            taps++;
                            deadline = now_ms() + MENU_DOUBLE_MS;
                        }
                    }
                }
            }
            /* a hold on a page reboots just like everywhere else - X only */
            if (mode_at && now_ms() - mode_at >= HOLD_REBOOT_MS) {
                log_msg("page %s: X held -> reboot", title);
                launcher_reboot();
            }
            if (taps > 0 && now_ms() >= deadline) {
                if (taps >= 2) return;
                taps = 0;
                break;   /* single tap on the menu key re-checks right away */
            }
        }
    }
}

/* ------------------------------------------------------------------ menu */

#define RC_LOCAL_PORT 8770
#define RC_MAGIC      0x58524331u /* "XRC1" */

struct rc_packet {
    uint32_t magic;
    uint16_t code;
    uint16_t value;
};

static int rc_udp_open(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RC_LOCAL_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void reboot_now(void);

static struct stream_server *g_stream;   /* the menu hands the screen back when the phone calls */

static int menu_loop(struct osd *d, int kfd, struct app_entry *apps, int count, int *selected) {
    int cursor = *selected;
    if (cursor >= count) cursor = 0;
    draw_screen(d, apps, count, cursor);
    osd_present(d);

    int rcfd = rc_udp_open();
    int64_t alt_down_at = 0;    /* second button: 1 tap = OK, 2 taps = close */
    int64_t mode_down_at = 0;   /* center button: runs on release, so a hold can reboot */
    int alt_taps = 0;
    int64_t alt_deadline = 0;
    int dirty = 0;
    int ret = MENU_CLOSED;

    while (!g_stop) {
        struct pollfd pfds[2];
        pfds[0] = (struct pollfd){.fd = kfd, .events = POLLIN};
        int nfds = 1;
        if (rcfd >= 0) pfds[nfds++] = (struct pollfd){.fd = rcfd, .events = POLLIN};
        int ready = poll(pfds, (nfds_t)nfds, 60);
        int64_t now = now_ms();
        hw_proximity_tick(now, g_pilot_unloaded);
        if (g_stream && stream_pending(g_stream, now)) {
            log_msg("menu: XREAL Stream is calling -> closing the menu");
            ret = MENU_CLOSED;
            break;
        }
        {
            int tcnt = 0;
            char tside = 0;
            if (hw_poll_temple_tap(&tcnt, &tside)) {
                log_msg("menu temple tap: %dx %c", tcnt, tside);
                if (tside == 'R' && tcnt == 2) {
                    char out[96] = {0};
                    int ok = keyboard_run(d, kfd, "KEYBOARD", "", out, sizeof(out));
                    if (ok && out[0] && access("/usrdata/opt/bin/xrealkbd", X_OK) == 0) {
                        pid_t pid = fork();
                        if (pid == 0) {
                            execl("/usrdata/opt/bin/xrealkbd", "xrealkbd", "--layout=ru-mac", out, (char *)NULL);
                            _exit(127);
                        }
                        if (pid > 0) waitpid(pid, NULL, 0);
                    }
                    dirty = 1;
                } else if (tside == 'L' && tcnt == 2) {
                    int rfd = open("/tmp/pose_recenter", O_WRONLY | O_CREAT, 0644);
                    if (rfd >= 0) close(rfd);
                } else if (tside == 'L' && tcnt == 3) {
                    char out[256] = {0};
                    run_capture("/usrdata/opt/bin/airmouse.sh", "", out, sizeof(out));
                    log_msg("menu tap 3xL -> airmouse: %s", out[0] ? out : "done");
                } else if (tside == 'R' && tcnt == 4 && !g_menu_lock) {
                    ret = MENU_CLOSED;
                    break;
                }
            }
        }

        if (ready > 0) {
            struct input_event evs[32];
            int nevs = 0;
            if (pfds[0].revents & POLLIN) {
                struct input_event ev;
                while (nevs < 32 && read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                    if (ev.type == EV_KEY && menu_takes_key(0, ev.code, now, g_menu_quiet_until))
                        evs[nevs++] = ev;
                }
            }
            if (rcfd >= 0 && nfds > 1 && (pfds[1].revents & POLLIN)) {
                struct rc_packet pkt;
                while (nevs < 32 && recv(rcfd, &pkt, sizeof(pkt), 0) == (ssize_t)sizeof(pkt)) {
                    if (ntohl(pkt.magic) != RC_MAGIC) continue;
                    if (!menu_takes_key(1, ntohs(pkt.code), now, g_menu_quiet_until)) continue;
                    struct input_event ev;
                    memset(&ev, 0, sizeof(ev));
                    ev.type = EV_KEY;
                    ev.code = ntohs(pkt.code);
                    ev.value = (int32_t)ntohs(pkt.value);
                    evs[nevs++] = ev;
                }
            }
            for (int i = 0; i < nevs; i++) {
                struct input_event ev = evs[i];
                {   /* key debug: `touch /tmp/keydebug` to see every button event */
                    int dbg = open("/tmp/keydebug", O_RDONLY);
                    if (dbg >= 0) {
                        close(dbg);
                        log_msg("key code=%d value=%d", ev.code, ev.value);
                    }
                }
                if (ev.code == KEY_CODE_MODE) {
                    /* the center button runs the entry on RELEASE: a long hold is a
                     * reboot, and acting on press would steal it */
                    if (ev.value == 1) {
                        mode_down_at = now_ms();
                    } else if (ev.value == 0) {
                        if (mode_down_at == 0) continue;
                        int64_t held = now_ms() - mode_down_at;
                        mode_down_at = 0;
                        if (held < HOLD_REBOOT_MS) {
                            if (count > 0) {
                                *selected = cursor;
                                ret = MENU_RUN;
                                goto out;
                            }
                        }
                    }
                } else if (ev.code == g_cfg.menu_key) {
                    if (ev.value == 1) {
                        alt_down_at = now_ms();
                    } else if (ev.value == 0) {
                        if (alt_down_at == 0) continue;   /* release of a press we never saw */
                        alt_down_at = 0;
                        alt_taps++;
                        alt_deadline = now_ms() + MENU_DOUBLE_MS;
                    }
                } else if (ev.code == KEY_CODE_UP && ev.value == 1) {
                    if (count > 0) cursor = (cursor + count - 1) % count;
                    dirty = 1;
                } else if (ev.code == KEY_CODE_DOWN && ev.value == 1) {
                    if (count > 0) cursor = (cursor + 1) % count;
                    dirty = 1;
                }
            }
        }

        now = now_ms();
        /* Only the center button reboots: ALT is a plain tap key here. */
        if (mode_down_at && now - mode_down_at >= HOLD_REBOOT_MS) {
            log_msg("menu: X held %lld ms -> reboot", (long long)(now - mode_down_at));
            reboot_now();
        }
        if (alt_taps > 0 && now >= alt_deadline) {
            int taps = alt_taps;
            alt_taps = 0;
            if (taps == 1) {
                if (count > 0) {
                    *selected = cursor;
                    ret = MENU_RUN;
                    goto out;
                }
            } else if (g_menu_lock) {
                /* Menu lock: the menu is the only thing holding the display up,
                 * so double tap is ignored; holding X still reboots the glasses. */
                log_msg("menu locked: %d taps ignored, staying", taps);
            } else {
                ret = MENU_CLOSED;   /* double click = exit */
                goto out;
            }
        }

        if (dirty) {
            draw_screen(d, apps, count, cursor);
            osd_present(d);
            dirty = 0;
        }
    }
out:
    if (rcfd >= 0) close(rcfd);
    return ret;
}

/* menu.list plus, on the Pilot-free DP host, a last entry that switches the DP picture */
static int load_menu_entries(struct app_entry *apps) {
    int max_apps = g_dp_host ? (MENU_MAX_APPS - 4) : MENU_MAX_APPS;
    int count = menu_load(MENU_LIST, apps, max_apps);
    if (count < 0) count = 0;
    if (g_dp_host && count < MENU_MAX_APPS) {
        /* 3D films over DP: ALT cycles OFF -> SBS -> TOP-BOTTOM, the menu stays open */
        memset(&apps[count], 0, sizeof(apps[count]));
        snprintf(apps[count].id, sizeof(apps[count].id), "zz-3d");
        snprintf(apps[count].name, sizeof(apps[count].name), "3D Mode: %s", hw_dp3d_name(hw_dp3d_get()));
        snprintf(apps[count].exec, sizeof(apps[count].exec), "@3d");
        snprintf(apps[count].kind, sizeof(apps[count].kind), "tool");
        count++;
    }
    if (g_dp_host && count < MENU_MAX_APPS) {
        memset(&apps[count], 0, sizeof(apps[count]));
        snprintf(apps[count].id, sizeof(apps[count].id), "zz-depth3d");
        snprintf(apps[count].name, sizeof(apps[count].name), "Depth 3D: %s", hw_depth3d_name(hw_depth3d_get()));
        snprintf(apps[count].exec, sizeof(apps[count].exec), "@depth3d");
        snprintf(apps[count].kind, sizeof(apps[count].kind), "tool");
        count++;
    }
    if (g_dp_host && count < MENU_MAX_APPS) {
        memset(&apps[count], 0, sizeof(apps[count]));
        snprintf(apps[count].id, sizeof(apps[count].id), "zz-depthmodel");
        snprintf(apps[count].name, sizeof(apps[count].name), "Depth Algo: %s", hw_depthmodel_name(hw_depthmodel_get()));
        snprintf(apps[count].exec, sizeof(apps[count].exec), "@depthmodel");
        snprintf(apps[count].kind, sizeof(apps[count].kind), "tool");
        count++;
    }
    if (g_dp_host && count < MENU_MAX_APPS) {
        memset(&apps[count], 0, sizeof(apps[count]));
        snprintf(apps[count].id, sizeof(apps[count].id), "zz-dp");
        snprintf(apps[count].name, sizeof(apps[count].name), "Enter to DP");
        snprintf(apps[count].exec, sizeof(apps[count].exec), "@dp");
        snprintf(apps[count].kind, sizeof(apps[count].kind), "tool");
        count++;
    }
    return count;
}

static int open_menu(int kfd, struct app_entry *apps, int *selected, int exit_dp) {
    struct osd display;
    run_scan();
    int count = load_menu_entries(apps);
    log_msg("menu open, apps=%d", count);

    /* buttons first, layers second: an app (AirMouse, a player) that holds event0 also
     * owns the OSD layers, and opening them would disturb its picture */
    if (keys_grab(kfd) != 0) {
        log_msg("menu: event0 busy (airmouse or a player running?), menu not opened");
        return -1;
    }
    pause_pilot();
    dp_show(0);   /* menu and apps get the memory and the display */
    if (osd_open(&display, g_cfg.rgb565) != 0) {
        log_msg("menu: osd open failed");
        keys_ungrab(kfd);
        resume_pilot();
        dp_show(g_dp_on);
        return -1;
    }
    if (exit_dp) {
        g_dp_on = 0;
        request_transport(LINK_PORTAL);
    }
    dp_link_down();
    mark_menu_open();
    /* Drain stale button presses buffered while the menu was loading */
    {
        struct input_event drain;
        while (read(kfd, &drain, sizeof(drain)) == (ssize_t)sizeof(drain)) {}
    }

    for (;;) {
        int result = menu_loop(&display, kfd, apps, count, selected);
        if (result != MENU_RUN || count == 0) break;
        struct app_entry chosen = apps[*selected];
        log_msg("chosen: id=%s exec=%s", chosen.id, chosen.exec);
        if (chosen.exec[0] == '@') {
            /* Builtin page: keep the OSD handle we already own and the buttons we
             * already hold. Handing the display back and reopening it cost the
             * picture on some boots - the second osd_open came up black. */
            if (!strcmp(chosen.exec, "@3d")) {
                hw_dp3d_cycle();
                log_msg("menu: 3D mode -> %s", hw_dp3d_name(hw_dp3d_get()));
            } else if (!strcmp(chosen.exec, "@depth3d")) {
                hw_depth3d_cycle();
                log_msg("menu: depth 3D -> %s", hw_depth3d_name(hw_depth3d_get()));
            } else if (!strcmp(chosen.exec, "@depthmodel")) {
                hw_depthmodel_cycle();
                log_msg("menu: depth model -> %s", hw_depthmodel_name(hw_depthmodel_get()));
            } else if (!strcmp(chosen.exec, "@dp")) {
                request_transport(LINK_DP);
                if (dp_link_up(8000)) {
                    g_dp_on = 1;
                    log_msg("menu: enter to DP");
                    break;   /* close the menu: the picture comes up */
                }
                log_msg("menu: enter to DP ignored (no DP signal)");
                dp_link_down();
            } else if (!strcmp(chosen.exec, "@portal")) {
                portal_sync();
                char action[256] = {0};
                int picked = portal_screen(&display, kfd, g_cfg.menu_key, action, sizeof(action));
                if (picked) {
                    /* The selected action needs exclusive ownership of the display
                     * and event0, just like an app selected from the main menu. */
                    keys_ungrab(kfd);
                    osd_close(&display);
                    unlink(MENU_MARK);
                    run_portal_action(action);
                    if (reopen_menu(&display, kfd, "portal action") != 0) break;
                }
            } else if (!strcmp(chosen.exec, "@settings")) {
                settings_screen(&display, kfd, g_cfg.menu_key);
            } else if (!strcmp(chosen.exec, "@files")) {
                /* портал очков: поднять сервер+telnet, показать адрес,
                 * погасить всё при закрытии страницы */
                char buf[1024] = {0};
                run_capture(FILES_SCRIPT, "--start", buf, sizeof(buf));
                log_msg("files: start -> %s", buf[0] ? buf : "no answer");
                page_screen(&display, kfd, FILES_SCRIPT, "WEB SERVER");
                run_capture(FILES_SCRIPT, "--stop", buf, sizeof(buf));
                log_msg("files: stop -> %s", buf[0] ? buf : "no answer");
            } else {
                page_screen(&display, kfd, "/usrdata/opt/net.sh", "NETWORK");
            }
        } else {
            /* real app: hand the display and the buttons over, take them back after */
            keys_ungrab(kfd);
            osd_close(&display);
            /* the menu does not hold event0 while an app runs: say so (airmouse.sh reads it) */
            unlink(MENU_MARK);
            launch_app(&chosen);
            if (strcmp(chosen.id, "airmouse") == 0) {
                /* AirMouse controls the host over DP: if it started, close the menu and
                 * show DP right away instead of spinning in reopen_menu while it grabs event0. */
                FILE *pf = fopen("/usrdata/opt/var/xrealmouse.pid", "r");
                int apid = 0;
                if (pf) { (void)fscanf(pf, "%d", &apid); fclose(pf); }
                if (apid > 0 && kill((pid_t)apid, 0) == 0) {
                    g_dp_on = 1;
                    request_transport(LINK_DP);
                    dp_link_up(8000);
                    log_msg("airmouse active (pid %d): switching to DP", apid);
                    break;
                }
            }
            if (reopen_menu(&display, kfd, chosen.id) != 0) break;
        }
        count = load_menu_entries(apps);
    }

    keys_ungrab(kfd);
    unlink(MENU_MARK);
    osd_close(&display);
    resume_pilot();
    log_msg("menu closed");
    if (g_dp_on) dp_link_up(8000);
    dp_show(g_dp_on);
    return 0;
}

/* Клавиатура по запросу: любой процесс (скрипт, будущий браузер) кладёт файл
 * /usrdata/opt/var/kb.req со строкой "заголовок|начальный текст|файл-ответа",
 * лаунчер рисует клавиатуру, забирает кнопки и пишет результат в файл-ответ. */
static void serve_keyboard_request(int kfd) {
    if (access(KB_REQ, F_OK) != 0) return;

    char line[512] = {0};
    FILE *f = fopen(KB_REQ, "r");
    if (f) {
        if (!fgets(line, sizeof(line), f)) line[0] = '\0';
        fclose(f);
    }
    unlink(KB_REQ);
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';

    char *title = line, *initial = (char *)"", *resp = (char *)"";
    char *p1 = strchr(line, '|');
    if (p1) {
        *p1 = '\0';
        initial = p1 + 1;
        char *p2 = strchr(initial, '|');
        if (p2) {
            *p2 = '\0';
            resp = p2 + 1;
        }
    }
    log_msg("keyboard: request title='%s' initial='%s' resp='%s'", title, initial, resp);

    struct osd display;
    if (keys_grab(kfd) != 0) {
        log_msg("keyboard: event0 busy, request dropped");
        return;
    }
    if (osd_open(&display, g_cfg.rgb565) != 0) {
        log_msg("keyboard: osd open failed");
        keys_ungrab(kfd);
        return;
    }
    pause_pilot();
    char out[96] = {0};
    int ok = keyboard_run(&display, kfd, title[0] ? title : "TEXT", initial, out, sizeof(out));
    keys_ungrab(kfd);
    osd_close(&display);
    resume_pilot();

    if (resp[0]) {
        FILE *rf = fopen(resp, "w");
        if (rf) {
            fprintf(rf, "%s\n", ok ? out : "");
            fclose(rf);
        }
    }
    log_msg("keyboard: done ok=%d text='%s'", ok, out);
}

/* Quick on-screen keyboard triggered by 2x tap on right temple:
 * draws over live DP (or launcher) and types confirmed text into the host via xrealkbd. */
static void open_quick_keyboard(int kfd) {
    struct osd display;
    if (keys_grab(kfd) != 0) {
        log_msg("quick_kb: event0 busy");
        return;
    }
    int saved_comp = osd_use_compositor;
    osd_use_compositor = 0; /* hardware ARGB8888 overlay: visible over live DP and when DP is paused */
    int rc = osd_open(&display, 0);
    osd_use_compositor = saved_comp;
    if (rc != 0) {
        log_msg("quick_kb: osd open failed");
        keys_ungrab(kfd);
        return;
    }
    char out[96] = {0};
    int ok = keyboard_run(&display, kfd, "KEYBOARD", "", out, sizeof(out));
    keys_ungrab(kfd);
    osd_close(&display);

    log_msg("quick_kb: done ok=%d text='%s'", ok, out);
    if (ok && out[0] && access("/usrdata/opt/bin/xrealkbd", X_OK) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            execl("/usrdata/opt/bin/xrealkbd", "xrealkbd", "--layout=ru-mac", out, (char *)NULL);
            _exit(127);
        }
        if (pid > 0) waitpid(pid, NULL, 0);
    }
}

/* --------------------------------------------------------------- snapshot */

/* Снимок экрана в BMP: рисуем тот же кадр в обычную память. Нужен, чтобы
 * проверять раскладку и шрифты без очков на голове. */
static int write_bmp(const char *path, const uint32_t *px, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int row = (w * 3 + 3) & ~3;
    uint32_t data = (uint32_t)row * (uint32_t)h;
    uint32_t size = 54 + data, off = 54, hsize = 40;
    int32_t iw = w, ih = h;
    uint16_t planes = 1, bpp = 24;
    unsigned char hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &size, 4);
    memcpy(hdr + 10, &off, 4);
    memcpy(hdr + 14, &hsize, 4);
    memcpy(hdr + 18, &iw, 4);
    memcpy(hdr + 22, &ih, 4);
    memcpy(hdr + 26, &planes, 2);
    memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &data, 4);
    fwrite(hdr, 1, sizeof(hdr), f);

    unsigned char *line = calloc(1, (size_t)row);
    if (!line) {
        fclose(f);
        return -1;
    }
    for (int y = h - 1; y >= 0; y--) {
        for (int x = 0; x < w; x++) {
            uint32_t v = px[(size_t)y * w + x];
            line[x * 3 + 0] = (unsigned char)(v & 0xff);
            line[x * 3 + 1] = (unsigned char)((v >> 8) & 0xff);
            line[x * 3 + 2] = (unsigned char)((v >> 16) & 0xff);
        }
        fwrite(line, 1, (size_t)row, f);
    }
    free(line);
    fclose(f);
    return 0;
}

static int snapshot(const char *what, const char *path) {
    const int w = OSD_WIDTH, h = OSD_HEIGHT;
    uint32_t *buf = calloc((size_t)w * h, 4);
    if (!buf) return 1;
    struct osd fake;
    osd_init_headless(&fake, buf, w, h, 0);

    if (!strcmp(what, "portal")) {
        int count = portal_render(&fake, 0);
        log_msg("snapshot portal: cards=%d", count);
    } else if (!strcmp(what, "keyboard")) {
        char text[64] = "192.168.0.205:8080";
        draw_keyboard_preview(&fake, "SEARCH", text);
        log_msg("snapshot keyboard");
    } else if (!strcmp(what, "files")) {
        draw_status(&fake, "WEB SERVER",
                    "PORTAL  http://169.254.1.1:8080\nFILES   /media_data  2143 MB free\nSHELL   telnet 169.254.1.1 2223",
                    "ALT = check    2xALT = close");
        log_msg("snapshot files");
    } else if (!strcmp(what, "menu")) {
        struct app_entry apps[MENU_MAX_APPS];
        run_scan();
        int count = menu_load(MENU_LIST, apps, MENU_MAX_APPS);
        if (count < 0) count = 0;
        draw_screen(&fake, apps, count, 0);
        log_msg("snapshot menu: apps=%d", count);
    } else {
        log_msg("snapshot: unknown page %s", what);
        free(buf);
        return 1;
    }

    int rc = write_bmp(path, buf, w, h);
    log_msg("snapshot %s -> %s rc=%d", what, path, rc);
    free(buf);
    return rc == 0 ? 0 : 1;
}

/* ---------------------------------------------------------------- daemon */

/* --dump [seconds]: log every key event that reaches event0. Used to learn
 * which codes the temple buttons really send (see README, "Диагностика"). */
static int dump_keys(int seconds) {
    int fd = keys_open();
    if (fd < 0) {
        log_msg("dump: cannot open event0");
        return 1;
    }
    log_msg("dump: start, %d s", seconds);
    int64_t end = now_ms() + (int64_t)seconds * 1000;
    struct { int code; int64_t at; } pressed[32];
    memset(pressed, 0, sizeof(pressed));

    while (now_ms() < end) {
        struct pollfd p = {.fd = fd, .events = POLLIN};
        if (poll(&p, 1, 200) <= 0) continue;
        struct input_event ev;
        while (read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type != EV_KEY) continue;
            int slot = ev.code % 32;
            if (ev.value == 1) {
                pressed[slot].code = ev.code;
                pressed[slot].at = now_ms();
                log_msg("dump: key %d down", ev.code);
            } else if (ev.value == 0) {
                int64_t held = pressed[slot].code == ev.code ? now_ms() - pressed[slot].at : -1;
                log_msg("dump: key %d up, held=%d ms", ev.code, (int)held);
            } else {
                log_msg("dump: key %d value %d", ev.code, ev.value);
            }
        }
    }
    log_msg("dump: done");
    close(fd);
    return 0;
}

void launcher_reboot(void);

void launcher_reboot(void) { reboot_now(); }

static void reboot_now(void) {
    /* Two stages, in order of politeness:
     *  1. SIGTERM to init - the line that reboots the glasses from a shell.
     *  2. If init does not take it within 3 s, cut the leash on the SoC watchdog:
     *     ar_wdt_service feeds it every second, so stopping the service makes the
     *     chip reset us on its own. That path does not involve init at all. */
    log_msg("reboot requested: init SIGTERM, then the hardware watchdog");
    sync();
    kill(1, SIGTERM);
    for (int i = 0; i < 60; i++) usleep(50000);
    execl("/bin/sh", "sh", "-c",
          "echo d > /etc/services/ar_wdt_service/supervise/control 2>/dev/null; "
          "echo k > /etc/services/ar_wdt_service/supervise/control 2>/dev/null; "
          "pkill -9 -f ar_wdt_service 2>/dev/null; "
          "echo heartbeat > /dev/watchdog 2>/dev/null; "
          "sleep 30", (char *)NULL);
    for (;;) usleep(500000);
}

static int dp_keys_zoom_enabled(void) {
    FILE *f = fopen("/usrdata/xreal_launcher.conf", "r");
    int v = 1; /* default: ZOOM in DP mode */
    if (f) {
        char l[128];
        while (fgets(l, sizeof l, f)) {
            if (!strncmp(l, "dp_keys_zoom=", 13)) v = atoi(l + 13);
        }
        fclose(f);
    }
    return v != 0;
}

static void dp_set_zoom(double z) {
    if (z < 1.0) z = 1.0;
    if (z > 2.5) z = 2.5;
    FILE *f = fopen("/tmp/dp_zoom", "w");
    if (f) { fprintf(f, "%.2f\n", z); fclose(f); }
}

int main(int argc, char **argv) {
    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    unlink("/tmp/anchor_lock");
    unlink(XR_LINK_PATH); /* stale intent from a previous launcher process */

    load_config();
    /* Menu lock (menu_lock=1 or pilot_autostart=0): once the menu is open,
     * closing it is blocked and any unexpected exit automatically reopens it. */
    g_menu_lock = (g_cfg.menu_lock || !g_cfg.pilot_autostart) ? 1 : 0;
    if (!g_cfg.pilot_autostart && access(PILOT_DOWN_FLAG, F_OK) == 0) {
        /* Pilot never started: dpgdc keeps the display, so the menu may close again */
        g_dp_host = 1;
        g_pilot_unloaded = 1;
        g_no_dp_mode = 1;
        g_menu_lock = 0;
        g_dp_on = g_cfg.dp_at_boot;
        /* menu frames go through dpgdc's GDC: same 3DoF follow and distance as DP */
        if (access("/usrdata/opt/var/no_compositor", F_OK) != 0) osd_use_compositor = 1;
    }
    mkdir("/usrdata/opt/var/log", 0755);

    if (argc > 1 && !strcmp(argv[1], "--shot")) {
        const char *what = argc > 2 ? argv[2] : "portal";
        const char *path = argc > 3 ? argv[3] : "/usrdata/opt/var/shot.bmp";
        return snapshot(what, path);
    }

    if (argc > 1 && !strcmp(argv[1], "--dump")) {
        int seconds = argc > 2 ? (int)strtol(argv[2], NULL, 10) : 60;
        if (seconds < 5) seconds = 5;
        return dump_keys(seconds);
    }

    int fd = keys_open();
    if (fd < 0) {
        log_msg("cannot open /dev/input/event0");
        return 1;
    }

    static struct app_entry apps[MENU_MAX_APPS];
    int selected = 0;
    int taps = 0;
    int was_down = 0;
    struct stream_server stream = {
        .tether.listener = -1, .direct.listener = -1, .loop.listener = -1,
        .client = -1, .control = -1, .status_fd = -1,
    };
    g_stream = &stream;
    hw_tunnel_apply();   /* USB Tunnel setting (off by default): bring xbulk up after a restart */
    if (g_dp_host) hw_boot_ec(); /* darken both lenses synchronously at boot (<1 ms) */
    int64_t first_tap = 0;
    int64_t last_tap = 0;
    int64_t alt_held_at = 0;   /* X or ALT pressed and not released: 6 s = reboot */
    int64_t no_dp_check_at = g_cfg.auto_unload_no_dp ? now_ms() + 6000 : 0;
    int auto_menu_tries = 0;
    int64_t auto_menu_at = g_cfg.pilot_autostart ? 0 : now_ms() + 2000;
    int64_t dp_boot_wait_at = 0;
    int64_t dp_boot_next_poll = 0;
    int64_t dp_boot_hard_stop = 0;
    int64_t dp_lost_since = 0;
    if (g_dp_host && g_dp_on) {
        if (dp_fps_active()) {
            auto_menu_at = 0;   /* real DP signal present: straight to the picture */
        } else {
            /* No DP signal yet: keep DP paused (no rainbow) and poll every 100ms up to 2.5s;
             * if DP arrives early, show it right away; otherwise fall back to the launcher menu. */
            g_dp_on = 0;
            auto_menu_at = 0;
            dp_boot_wait_at = now_ms() + 2500;
            dp_boot_hard_stop = now_ms() + 12000;   /* cap for waiting out an EDID switch */
            dp_boot_next_poll = now_ms() + 100;
        }
    }
    if (g_dp_host) dp_show(g_dp_on);
    int up_was = 0, dn_was = 0, alt_was = 0;
    double dp_zoom = 1.0;
    int64_t up_hold_next = 0, dn_hold_next = 0;

    log_msg("build: %s", BUILD_TAG);
    if (g_dp_host) log_msg("pilot-free DP host: dp_at_boot=%d, menu=%d X clicks, DP switch = first menu item", g_cfg.dp_at_boot, g_cfg.clicks_menu_dp);
    log_msg("started (menu=%d clicks, reboot=hold 3s, airmouse=%d clicks, gesture key=%d, menu key=%d, settle=%d ms, auto_unload_no_dp=%d, pilot_autostart=%d)",
            g_cfg.clicks_menu, g_cfg.clicks_airmouse, g_cfg.gesture_key, g_cfg.menu_key, g_cfg.settle_ms, g_cfg.auto_unload_no_dp, g_cfg.pilot_autostart);
    while (!g_stop) {
        int64_t now = now_ms();
        /* Drain DP edges before sampling state. A sensor ioctl can span a whole
         * click. Keep state polling as fallback if another reader has grabbed evdev. */
        static int64_t debug_next;
        if (now >= debug_next && !access("/tmp/dpkeys.debug", F_OK)) {
            log_msg("keys fd=%d dp=%d stream=%d taps=%d", fd, g_dp_on, !!stream.player, taps);
            debug_next = now + 1000;
        }
        int edges = 0;
        if (g_dp_host && g_dp_on && !stream.player) {
            struct input_event ev;
            while (read(fd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
                if (ev.type != EV_KEY || ev.code != g_cfg.gesture_key || ev.value == 2) continue;
                edges = 1;
                if (!access("/tmp/dpkeys.debug", F_OK)) log_msg("key %d value %d", ev.code, ev.value);
                if (ev.value == 1) was_down = 1;
                else if (was_down) {
                    was_down = 0;
                    if (!taps) first_tap = now;
                    taps++;
                    last_tap = now;
                }
            }
        }
        int down = edges ? was_down : keys_is_down(fd, g_cfg.gesture_key);
        if (dp_boot_wait_at && now >= dp_boot_next_poll) {
            dp_boot_next_poll = now + 100;
            int switching = access("/tmp/dp-edid.busy", F_OK) == 0 ||
                            access(DP_FPS_HOLD, F_OK) == 0;
            if (dp_fps_active()) {
                dp_boot_wait_at = 0;
                log_msg("dp_at_boot: DP signal active -> showing DP");
                g_dp_on = 1;
                dp_show(1);
            } else if (switching && now < dp_boot_hard_stop) {
                /* The boot EDID switch is still running (dp-edid.sh holds fps at 0 on
                 * purpose), so 0 here means "not yet", not "no host". Keep waiting, but
                 * never past the hard cap: a switch that never finishes is a real failure. */
                dp_boot_wait_at = now + 100;
            } else if (now >= dp_boot_wait_at) {
                dp_boot_wait_at = 0;
                log_msg("dp_at_boot: no DP signal -> opening menu instead of rainbow");
                g_dp_on = 0;
                dp_show(0);
                auto_menu_at = now;
            }
        }
        if (g_dp_host && g_dp_on && !stream.player) {
            if (dp_fps_active() || access("/tmp/dp-edid.busy", F_OK) == 0) {
                dp_lost_since = 0;
            } else {
                if (dp_lost_since == 0) dp_lost_since = now;
                if (now - dp_lost_since >= 2500) {
                    dp_lost_since = 0;
                    log_msg("DP signal lost -> switching to launcher menu");
                    g_dp_on = 0;
                    dp_show(0);
                    auto_menu_at = now;
                }
            }
        } else {
            dp_lost_since = 0;
        }
        if (no_dp_check_at && now >= no_dp_check_at) {
            no_dp_check_at = 0;
            if (!dp_fps_active() && find_pilot() > 0) {
                log_msg("no DP signal after boot -> auto-unloading pilot (prevents 20s DP/USB reset loop)");
                g_no_dp_mode = 1;
                pause_pilot();
            }
        }
        /* pilot_autostart=0: boot straight into the menu. Pilot is what brings the
         * display pipeline up, so wait for it and let open_menu() take the
         * buttons and release pilot in one go. A failed osd_open means the VO is
         * not answering yet - retry, but do not hammer it. */
        if (auto_menu_at && now >= auto_menu_at) {
            if (g_pilot_unloaded || find_pilot() > 0) {
                log_msg("auto menu: opening (try %d, pilot_unloaded=%d)", auto_menu_tries + 1, g_pilot_unloaded);
                if (open_menu(fd, apps, &selected, 0) == 0) {
                    /* Locked mode: the menu is what keeps the panel alive, so a
                     * return means something closed it under us - bring it back. */
                    auto_menu_tries = 0;
                    auto_menu_at = g_menu_lock ? now_ms() + 800 : 0;
                } else if (!g_menu_lock && ++auto_menu_tries >= 10) {
                    auto_menu_at = 0;
                    log_msg("auto menu: giving up after %d tries", auto_menu_tries);
                } else {
                    auto_menu_at = now_ms() + 1200;
                }
            } else if (!g_menu_lock && ++auto_menu_tries >= 40) {
                auto_menu_at = 0;
                log_msg("auto menu: no pilot, giving up");
            } else {
                auto_menu_at = now_ms() + 500;
            }
        }
        /* Only X reboots (hold). ALT is a plain tap key on this unit, so it is not
         * part of the hold at all. The old 6-click series stays gone. */
        int x_down = keys_is_down(fd, KEY_CODE_MODE);
        if (x_down == 1) {
            if (alt_held_at == 0) alt_held_at = now;
            else if (now - alt_held_at >= HOLD_REBOOT_MS) {
                log_msg("X held %lld ms -> reboot", (long long)(now - alt_held_at));
                reboot_now();
            }
        } else {
            if (g_dp_host && alt_held_at > 0) {
                int64_t held = now - alt_held_at;
                if (held >= 1000 && held < HOLD_REBOOT_MS) {
                    int rfd = open("/tmp/pose_recenter", O_WRONLY | O_CREAT, 0644);
                    if (rfd >= 0) close(rfd);
                    taps = 0; was_down = 0; /* long press is recenter, not a tap */
                    log_msg("X held %lld ms -> 3DoF recenter", (long long)held);
                }
            }
            alt_held_at = 0;
        }
        stream_tick(&stream, now);
        if (stream.player) hw_app_tick(now, g_pilot_unloaded);
        else hw_proximity_tick(now, g_pilot_unloaded);

        /* Temple-tap gestures (2x/3x left or right temple, worn-only):
         *   2x Right -> quick on-screen keyboard (+ USB HID xrealkbd in DP mode)
         *   3x Right -> DP Menu / Launcher Menu
         *   2x Left  -> 3DoF recenter (or zoom reset); during MiniPlay video -> peek (in the player)
         *   3x Left  -> toggle AirMouse */
        {
            int tcnt = 0;
            char tside = 0;
            if (hw_poll_temple_tap(&tcnt, &tside)) {
                log_msg("temple tap: %dx %c", tcnt, tside);
                if (tside == 'R' && tcnt == 2 && !stream.player) {
                    open_quick_keyboard(fd);
                } else if (tside == 'R' && tcnt == 3 && !stream.player) {
                    if (g_dp_host && g_dp_on) {
                        if (dp_menu_screen(fd, g_cfg.menu_key)) {
                            open_menu(fd, apps, &selected, 1);
                        }
                    } else {
                        open_menu(fd, apps, &selected, 0);
                    }
                } else if (tside == 'L' && tcnt == 2 && stream.player) {
                    /* MiniPlay handles 2x left itself (see-through peek) */
                } else if (tside == 'L' && tcnt == 2) {
                    if (g_dp_on && dp_zoom > 1.01) {
                        dp_zoom = 1.0;
                        dp_set_zoom(1.0);
                    } else {
                        int rfd = open("/tmp/pose_recenter", O_WRONLY | O_CREAT, 0644);
                        if (rfd >= 0) close(rfd);
                    }
                } else if (tside == 'L' && tcnt == 3 && !stream.player) {
                    char out[256] = {0};
                    run_capture("/usrdata/opt/bin/airmouse.sh", "", out, sizeof(out));
                    log_msg("temple tap 3xL -> airmouse: %s", out[0] ? out : "done");
                }
            }
        }

        if (g_dp_host) {
            /* In DP mode: "+" / "-" control either virtual loupe ZOOM (default) or VOLUME
             * (selectable in DP MENU -> +/- Keys). Holding "+" or "-" repeats quickly. */
            int up = keys_is_down(fd, KEY_CODE_UP) == 1, dn = keys_is_down(fd, KEY_CODE_DOWN) == 1;
            int zoom_mode = g_dp_on && dp_keys_zoom_enabled();
            if (zoom_mode) {
                int step = 0;
                if (up && !up_was) { step = +1; up_hold_next = now + 320; }
                else if (up && now >= up_hold_next) { step = +1; up_hold_next = now + 140; }
                if (dn && !dn_was) { step = -1; dn_hold_next = now + 320; }
                else if (dn && now >= dn_hold_next) { step = -1; dn_hold_next = now + 140; }
                if (step != 0) {
                    dp_zoom += step * 0.25;
                    if (dp_zoom < 1.0) dp_zoom = 1.0;
                    if (dp_zoom > 2.5) dp_zoom = 2.5;
                    dp_set_zoom(dp_zoom);
                    log_msg("dp zoom %.2fx", dp_zoom);
                }
            } else if ((up_was && !up) || (dn_was && !dn)) {
                hw_load();
                int v = g_hw.volume + (up_was && !up ? 100 : -100);
                if (v < 0) v = 0;
                if (v > 1000) v = 1000;
                g_hw.volume = v;
                hw_set_volume(v);
                hw_save();
                log_msg("volume %d", v);
            }
            up_was = up;
            dn_was = dn;

            /* Short ALT tap outside menu (when AirMouse is not active):
             * if virtual loupe is active (>1.0x), reset loupe to 1.0x immediately;
             * otherwise recenter 3DoF (Anchor). */
            int alt = keys_is_down(fd, g_cfg.menu_key) == 1;
            if (alt_was && !alt) {
                int am_active = 0;
                FILE *pf = fopen("/usrdata/opt/var/xrealmouse.pid", "r");
                if (pf) {
                    int apid = 0;
                    if (fscanf(pf, "%d", &apid) == 1 && apid > 0 && kill((pid_t)apid, 0) == 0) am_active = 1;
                    fclose(pf);
                }
                if (!am_active) {
                    if (g_dp_on && dp_zoom > 1.01) {
                        dp_zoom = 1.0;
                        dp_set_zoom(1.0);
                        log_msg("ALT tap -> dp zoom reset 1.0x");
                    } else {
                        int rfd = open("/tmp/pose_recenter", O_WRONLY | O_CREAT, 0644);
                        if (rfd >= 0) close(rfd);
                        log_msg("ALT tap -> 3DoF recenter");
                    }
                }
            }
            alt_was = alt;
        }
        if (down == 1 && !was_down) {
            was_down = 1;
        } else if (down == 0 && was_down) {
            was_down = 0;
            if (taps == 0) first_tap = now;
            taps++;
            last_tap = now;
        } else if (down < 0) {
            close(fd);
            usleep(200000);
            fd = keys_open();
            continue;
        }

        /* decide only when the series is over: a pause longer than settle_ms, or
         * a series that has been running for more than 6 s without a decision */
        if (taps > 0 && (now - last_tap >= g_cfg.settle_ms || now - first_tap > 6000)) {
            int series = taps;
            taps = 0;
            if (g_dp_host && (series == g_cfg.clicks_menu_dp || (g_dp_on && series == g_cfg.clicks_menu)) && !stream.player) {
                if (g_dp_on) {
                    log_msg("%dxX in DP -> DP overlay menu", series);
                    if (dp_menu_screen(fd, g_cfg.menu_key)) {
                        open_menu(fd, apps, &selected, 1);
                    }
                    taps = was_down = alt_was = 0;
                    alt_held_at = 0;
                    log_msg("DP overlay closed");
                } else {
                    open_menu(fd, apps, &selected, 0);
                }
            } else if (stream.player) {
                /* The player owns the temple keys while it streams (clicks, AirMouse, menu):
                 * a burst of presses there must not reboot the glasses or start AirMouse. */
                log_msg("series of %d ignored: stream player running", series);
            } else if (series == g_cfg.clicks_menu && !stream.player) {
                open_menu(fd, apps, &selected, 0);
                if (g_menu_lock) {
                    auto_menu_tries = 0;
                    auto_menu_at = now_ms() + 800;
                }
            } else if (series == g_cfg.clicks_airmouse) {
                char out[256] = {0};
                run_capture("/usrdata/opt/bin/airmouse.sh", "", out, sizeof(out));
                log_msg("airmouse hotkey: %s", out[0] ? out : "done");
            } else {
                log_msg("series of %d ignored", series);
            }
        }
        if (now_ms() >= g_next_kb_check) {
            g_next_kb_check = now_ms() + 200;
            serve_keyboard_request(fd);
        }
        usleep(12000);
    }

    unlink(XR_LINK_PATH);
    stream_close(&stream);
    resume_pilot();
    close(fd);
    _exit(0);
}
