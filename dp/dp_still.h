/* dp_still.h - when to move the OLED window by a pixel against burn-in.
 * Fed with a coarse luma grid of the frame on screen (the HDR scene sampler's 64x36 points).
 * A picture that stays put for STILL_MS makes a shift due. A one-pixel jump is visible on a
 * still picture (user, 2026-12-24), so it waits for the next big change and hides in it; if
 * none comes, it happens at STILL_MAX_MS. Moving pictures never get one. */
#ifndef DP_STILL_H
#define DP_STILL_H
#include <stdint.h>
#include <string.h>
enum { STILL_N = 64 * 36, STILL_NOISE = 4, STILL_MS = 180000, STILL_MAX_MS = 300000, STILL_GAP_MS = 5000 };
struct dp_still { uint8_t prev[STILL_N]; int have, due; int64_t since, last; };
/* 1 = shift now */
static int dp_still_feed(struct dp_still *s, const uint8_t *cur, int64_t ms) {
    int n = 0, fire = 0;
    if (!s->have || ms - s->last > STILL_GAP_MS) {      /* start, or nobody watched for a while */
        s->have = 1; s->due = 0; s->since = ms;
    } else {
        for (int i = 0; i < STILL_N; i++) { int d = cur[i] - s->prev[i]; n += d > STILL_NOISE || d < -STILL_NOISE; }
        if (n * 20 > STILL_N) {                         /* over 5 %: not still */
            fire = s->due && n * 4 >= STILL_N;          /* a quarter of it changed: hides the jump */
            s->since = ms;
        } else if (ms - s->since >= STILL_MAX_MS) { fire = 1; s->since = ms; }
        else if (ms - s->since >= STILL_MS) s->due = 1;
        if (fire) s->due = 0;
    }
    memcpy(s->prev, cur, STILL_N);
    s->last = ms;
    return fire;
}
#endif
