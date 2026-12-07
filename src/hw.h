#ifndef XREAL_HW_H
#define XREAL_HW_H

#include <stdint.h>
#include "osd.h"

#define GLASSES_CONF_PATH "/usrdata/opt/var/glasses.conf"

struct hw_settings {
    int brightness;     /* 0..500, default 500 (100% max) */
    int dimming;        /* 1..253, default 253 (max dark) */
    int volume;         /* 0..1000, default 800 (80%) */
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

/* Hold either temple button this long and the launcher reboots the glasses. */
#define HOLD_REBOOT_MS 3000
void launcher_reboot(void);

/* Call periodically while Pilot is unloaded. Handles worn/removed transitions:
 * removed -> EC clear (1), OLED off, CPU power-save;
 * worn    -> EC dimming, OLED on, brightness restored, CPU restored. */
void hw_proximity_tick(int64_t now_ms, int pilot_unloaded);

/* Builtin @settings page drawn by the launcher itself. */
void settings_screen(struct osd *d, int kfd, int menu_key);
/* Returns 1 if the user chose "Exit to Launcher", 0 if closed back to live DP. */
int dp_menu_screen(int kfd, int menu_key);

#endif
