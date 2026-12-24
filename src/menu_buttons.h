#ifndef XREAL_MENU_BUTTONS_H
#define XREAL_MENU_BUTTONS_H
#include <stdint.h>
#include "keys.h"

enum { MENU_DOUBLE_MS = 550, MENU_HOLD_MS = 900, MENU_IDLE_MS = 20000 };
enum menu_press { PRESS_NONE, PRESS_SELECT, PRESS_BACK };
struct menu_buttons {
    int64_t x_down, alt_down, deadline;
};

/* A release from the previous screen is harmless. Never select a card while
 * the second ALT press is still down or while a hold is in progress. */
static inline enum menu_press menu_button(struct menu_buttons *b, int alt,
                                          int code, int value, int64_t now)
{
    if (value != 0 && value != 1) return PRESS_NONE;
    if (code == KEY_CODE_MODE) {
        b->deadline = 0;
        if (value) b->x_down = now;
        else if (b->x_down) {
            int held = now - b->x_down >= MENU_HOLD_MS;
            b->x_down = 0;
            return held ? PRESS_BACK : PRESS_SELECT;
        }
    } else if (code == alt) {
        if (value) b->alt_down = now;
        else if (b->alt_down) {
            int back = now - b->alt_down >= MENU_HOLD_MS ||
                       (b->deadline && b->alt_down <= b->deadline);
            b->alt_down = 0;
            b->deadline = back ? 0 : now + MENU_DOUBLE_MS;
            if (back) return PRESS_BACK;
        }
    } else if (value) b->deadline = 0;
    return PRESS_NONE;
}

static inline enum menu_press menu_tick(struct menu_buttons *b, int64_t now)
{
    if ((b->x_down && now - b->x_down >= MENU_HOLD_MS) ||
        (b->alt_down && now - b->alt_down >= MENU_HOLD_MS)) return PRESS_BACK;
    if (!b->alt_down && b->deadline && now >= b->deadline) {
        b->deadline = 0;
        return PRESS_SELECT;
    }
    return PRESS_NONE;
}
/* Does the menu take this key event?
 * xreal_rc_glass sends every button twice: written into event0 and as a UDP copy.
 * The menu holds event0 and gets the first one, so the copy would be a second
 * press; only the remote's own codes (0xFF00 and up) come by UDP alone.
 * Until quiet_until the presses still belong to the app that has just closed. */
static inline int menu_takes_key(int from_udp, int code, int64_t now, int64_t quiet_until)
{
    if (from_udp && code < 0xFF00) return 0;
    return now >= quiet_until;
}

#endif
