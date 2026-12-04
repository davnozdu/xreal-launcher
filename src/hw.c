/* Direct pilotless hardware controls for XREAL One Pro:
 *   - Electrochromic lens dimming (/dev/ec ioctls)
 *   - OLED screen power & brightness (/lib/libdisplayservice.so)
 *   - Global audio volume (/lib/libaudio.so -> audio_service)
 *   - Proximity sensor wearing detection (/dev/cap_sensor ioctl)
 *   - Builtin @settings menu page (Brightness, Lens Dimming, Global Volume) */

#include "hw.h"
#include "keys.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define EC_SET_LEFT   0x40026502UL
#define EC_SET_RIGHT  0x40026503UL
#define CAP_GET_STATE 0x80014901UL  /* 1 = near/worn, 2 = far/removed */

#define CPU_MAX_PATH  "/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq"
#define LAUNCHER_CONF "/usrdata/xreal_launcher.conf"
#define AUTOSTART_KEY "pilot_autostart="

struct hw_settings g_hw = {
    .brightness = 500,  /* default: maximum brightness */
    .dimming    = 253,  /* default: maximum lens dimming */
    .volume     = 800,  /* default: 80% global volume */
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
static int (*g_get_vol)(int *) = NULL;

static int g_prox_state = -1;       /* 1 = worn, 0 = removed, -1 = unknown */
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

void hw_load(void) {
    g_hw.brightness = 500;
    g_hw.dimming    = 253;
    g_hw.volume     = 800;
    FILE *f = fopen(GLASSES_CONF_PATH, "r");
    if (!f) return;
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
    }
    fclose(f);
}

void hw_save(void) {
    FILE *f = fopen(GLASSES_CONF_PATH, "w");
    if (!f) return;
    fprintf(f, "brightness=%d\ndimming=%d\nvolume=%d\n",
            g_hw.brightness, g_hw.dimming, g_hw.volume);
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

void hw_apply_active(void) {
    hw_load();
    int worn = hw_is_worn();
    if (worn == 0) {
        g_prox_state = 0;
        hw_set_ec(1);
        hw_set_screen(0);
        hw_set_powersave(1);
    } else {
        g_prox_state = 1;
        hw_set_powersave(0);
        hw_set_screen(1);
        hw_set_brightness(g_hw.brightness);
        hw_set_ec(g_hw.dimming);
        hw_set_volume(g_hw.volume);
    }
}

void hw_proximity_tick(int64_t now_ms, int pilot_unloaded) {
    if (!pilot_unloaded) {
        g_prox_state = -1;
        g_prox_off_since = 0;
        return;
    }
    if (now_ms < g_prox_next_poll) return;
    g_prox_next_poll = now_ms + 250;

    int worn = hw_is_worn();
    if (worn < 0) return;

    if (worn == 1) {
        g_prox_off_since = 0;
        if (g_prox_state != 1) {
            g_prox_state = 1;
            hw_set_powersave(0);
            hw_set_screen(1);
            hw_set_brightness(g_hw.brightness);
            hw_set_ec(g_hw.dimming);
        }
    } else {
        if (g_prox_off_since == 0) g_prox_off_since = now_ms;
        if (g_prox_state != 0 && now_ms - g_prox_off_since >= 600) {
            g_prox_state = 0;
            hw_set_ec(1);
            hw_set_screen(0);
            hw_set_powersave(1);
        }
    }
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

static int autostart_get(void) {
    FILE *f = fopen(LAUNCHER_CONF, "r");
    if (!f) return 0;
    char line[200];
    int value = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, AUTOSTART_KEY, strlen(AUTOSTART_KEY))) {
            value = (int)strtol(line + strlen(AUTOSTART_KEY), NULL, 10) ? 1 : 0;
            break;
        }
    }
    fclose(f);
    return value;
}

static void autostart_set(int value) {
    /* The launcher config stays the single source of truth for the boot mode,
     * so the switch only has to rewrite one line of it. */
    const char *tmp = LAUNCHER_CONF ".new";
    FILE *in = fopen(LAUNCHER_CONF, "r");
    FILE *out = fopen(tmp, "w");
    if (!out) {
        if (in) fclose(in);
        return;
    }
    int found = 0;
    if (in) {
        char line[400];
        while (fgets(line, sizeof(line), in)) {
            if (!strncmp(line, AUTOSTART_KEY, strlen(AUTOSTART_KEY))) {
                fprintf(out, "pilot_autostart=%d\n", value ? 1 : 0);
                found = 1;
            } else {
                fputs(line, out);
            }
        }
        fclose(in);
    }
    if (!found) fprintf(out, "pilot_autostart=%d\n", value ? 1 : 0);
    fclose(out);
    rename(tmp, LAUNCHER_CONF);
    sync();
}

static void draw_settings(struct osd *d, int row, int editing) {
    int w = d->width, h = d->height;
    osd_fill(d, 0, 0, w, h, 4);

    int pw = w * 54 / 100;
    int ph = h * 46 / 100;
    int px = (w - pw) / 2, py = (h - ph) / 2;

    osd_fill(d, px - 6, py - 6, pw + 12, ph + 12, 70);
    osd_fill(d, px, py, pw, ph, 18);

    int title_h = 64;
    int footer_h = 48;
    osd_fill(d, px, py, pw, title_h, 34);
    osd_text(d, px + 36, py + 20, "SETTINGS", 3, 20);

    const char *labels[4] = {"Brightness", "Lens Dimming", "Global Volume", "Pilot Autostart"};
    char val_str[4][24];
    int pct[4];

    pct[0] = g_hw.brightness * 100 / 500;
    snprintf(val_str[0], sizeof(val_str[0]), "%d%%", pct[0]);

    int eci = ec_index_of(g_hw.dimming);
    pct[1] = eci * 100 / (EC_LEVEL_COUNT - 1);
    snprintf(val_str[1], sizeof(val_str[1]), "%s", k_ec_names[eci]);

    pct[2] = g_hw.volume * 100 / 1000;
    snprintf(val_str[2], sizeof(val_str[2]), "%d%%", pct[2]);

    int autostart = autostart_get();
    snprintf(val_str[3], sizeof(val_str[3]), "%s", autostart ? "ON" : "OFF");

    int row_h = 76;
    int top = py + title_h + 20;
    for (int i = 0; i < 4; i++) {
        int y = top + i * row_h;
        if (i == row) {
            if (editing) osd_box(d, px + 16, y, pw - 32, row_h - 10, 36, 78, 118);
            else osd_fill(d, px + 16, y, pw - 32, row_h - 10, 56);
        }
        osd_text(d, px + 36, y + 22, labels[i], 2, 18);
        if (i < 3) draw_bar(d, px + 360, y + 20, 340, 26, pct[i], i == row && editing);
        osd_text(d, px + 725, y + 22, val_str[i], 2, 12);
    }

    osd_fill(d, px, py + ph - footer_h, pw, footer_h, 34);
    osd_text(d, px + 36, py + ph - footer_h + 16,
             editing ? "+/- adjust   ALT = done   2xALT = back"
                     : "+/- select   ALT = edit   2xALT = back",
             2, 46);
}

static void adjust_row(int row, int delta) {
    if (row == 0) {
        g_hw.brightness = clamp_int(g_hw.brightness + delta * 50, 0, 500);
        hw_set_brightness(g_hw.brightness);
    } else if (row == 1) {
        int idx = clamp_int(ec_index_of(g_hw.dimming) + delta, 0, EC_LEVEL_COUNT - 1);
        g_hw.dimming = k_ec_levels[idx];
        hw_set_ec(g_hw.dimming);
    } else if (row == 2) {
        g_hw.volume = clamp_int(g_hw.volume + delta * 100, 0, 1000);
        hw_set_volume(g_hw.volume);
    } else if (row == 3) {
        autostart_set(!autostart_get());
    }
}

void settings_screen(struct osd *d, int kfd, int menu_key) {
    hw_load();
    int row = 0;
    int editing = 0;
    int dirty = 1;
    int64_t alt_down_at = 0;
    int64_t mode_down_at = 0;
    int alt_taps = 0;
    int64_t alt_deadline = 0;

    for (;;) {
        if (dirty) {
            draw_settings(d, row, editing);
            osd_present(d);
            dirty = 0;
        }
        struct pollfd p = {.fd = kfd, .events = POLLIN};
        int ready = poll(&p, 1, 60);
        int64_t now = hw_now_ms();
        hw_proximity_tick(now, 1);

        if (ready > 0) {
            struct input_event ev;
            while (read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type != EV_KEY) continue;
                if (ev.code == KEY_CODE_MODE) {
                    /* act on release so a hold can mean "reboot" */
                    if (ev.value == 1) {
                        mode_down_at = hw_now_ms();
                    } else if (ev.value == 0) {
                        if (mode_down_at && hw_now_ms() - mode_down_at < HOLD_REBOOT_MS) {
                            if (row == 3) autostart_set(!autostart_get());
                            else editing = !editing;
                            dirty = 1;
                        }
                        mode_down_at = 0;
                    }
                } else if (ev.code == menu_key) {
                    if (ev.value == 1) {
                        alt_down_at = hw_now_ms();
                    } else if (ev.value == 0) {
                        if (alt_down_at == 0) continue;
                        alt_down_at = 0;
                        alt_taps++;
                        alt_deadline = hw_now_ms() + 380;
                    }
                } else if (ev.code == KEY_CODE_UP && ev.value == 1) {
                    if (editing && row < 3) adjust_row(row, +1);
                    else row = (row + 3) % 4;
                    dirty = 1;
                } else if (ev.code == KEY_CODE_DOWN && ev.value == 1) {
                    if (editing && row < 3) adjust_row(row, -1);
                    else row = (row + 1) % 4;
                    dirty = 1;
                }
            }
        }

        now = hw_now_ms();
        if ((alt_down_at && now - alt_down_at >= HOLD_REBOOT_MS) ||
            (mode_down_at && now - mode_down_at >= HOLD_REBOOT_MS)) {
            hw_save();
            launcher_reboot();   /* never returns */
        }
        if (alt_taps > 0 && now >= alt_deadline) {
            int taps = alt_taps;
            alt_taps = 0;
            if (taps >= 2) {
                hw_save();
                return;
            }
            editing = !editing;
            dirty = 1;
        }
    }
}
