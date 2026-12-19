#ifndef XREAL_HW_H
#define XREAL_HW_H

#include <stdint.h>
#include "osd.h"

#define GLASSES_CONF_PATH "/usrdata/opt/var/glasses.conf"

struct hw_settings {
    int brightness;      /* 0..500, default 500 (100% max) */
    int dimming;         /* 1..253, default 253 (max dark) */
    int volume;          /* 0..1000, default 800 (80%) */
    int auto_brightness; /* 0 = off, 1 = on (IMX681 camera ALS, OLED only) */
};

extern struct hw_settings g_hw;

void hw_load(void);
void hw_save(void);

int  hw_set_ec(int duty);
int  hw_set_brightness(int val);
int  hw_set_screen(int on);
int  hw_set_volume(int val);
int  hw_is_worn(void);  /* 1 = worn/near, 0 = off/far, -1 = error */

/* Apply full active state (max dark EC + max brightness + OLED on + volume)
 * or power-save state if glasses are currently taken off. */
void hw_apply_active(void);
/* Synchronously apply saved EC dimming to both lenses at boot (<1 ms via /dev/ec). */
void hw_boot_ec(void);

/* Hold either temple button this long and the launcher reboots the glasses. */
#define HOLD_REBOOT_MS 3000
void launcher_reboot(void);

/* Call periodically while Pilot is unloaded. Handles worn/removed transitions:
 * removed -> EC clear (1), OLED off, CPU power-save;
 * worn    -> EC dimming, OLED on, brightness restored, CPU restored. */
void hw_proximity_tick(int64_t now_ms, int pilot_unloaded);
/* Same while an app runs: the launcher stays the only owner of EC lens dimming and OLED
 * brightness (ALS included); screen/CPU power-save on removal are left to the app. */
void hw_app_tick(int64_t now_ms, int pilot_unloaded);
/* Drop stale app signals (peek flag) after an app exits / at start. */
void hw_lens_reset_flags(void);

/* Non-blocking poll for 2x/3x temple tap gestures from phost (/dev/shm/xreal_pose).
 * Only fires when glasses are worn (hw_is_worn == 1).
 * Returns 1 if a new gesture arrived (fills *out_count = 2|3, *out_side = 'L'|'R'). */
int hw_poll_temple_tap(int *out_count, char *out_side);

/* Builtin @settings page drawn by the launcher itself. */
void settings_screen(struct osd *d, int kfd, int menu_key);
/* start or stop the USB Tunnel (xbulk) to match the usb_tunnel setting; never blocks */
void hw_tunnel_apply(void);
/* "Internet via Tunnel": apps get libxtun.so preloaded (falls back to the network by itself) */
int hw_internet_tunnel(void);
/* Returns 1 if the user chose "Exit to Launcher", 0 if closed back to live DP. */
int dp_menu_screen(int kfd, int menu_key);
/* 3D films over DP (dpgdc reads dp_3d from the config): 0 = off, 1 = SBS, 2 = TB */
int hw_dp3d_get(void);
void hw_dp3d_cycle(void);
const char *hw_dp3d_name(int mode);
/* Depth 3D (2D->3D in dpgdc): 0 off, 1 gentle, 2 balanced, 3 strong, 4 boost; model 0 new, 1 old */
int hw_depth3d_get(void);
void hw_depth3d_cycle(void);
const char *hw_depth3d_name(int mode);
int hw_depthmodel_get(void);
void hw_depthmodel_cycle(void);
const char *hw_depthmodel_name(int mode);

#endif
