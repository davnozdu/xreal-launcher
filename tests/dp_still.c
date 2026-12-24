#include <assert.h>
#include <stdio.h>
#include "../dp/dp_still.h"
static struct dp_still s; static uint8_t g[STILL_N]; static int64_t t;
static int run(int64_t ms, int moving) {   /* returns the number of shifts */
    int n = 0;
    for (int64_t e = t + ms; t < e; t += 250) { if (moving) for (int i = 0; i < moving; i++) g[i] += 40; n += dp_still_feed(&s, g, t); }
    return n;
}
int main(void) {
    assert(run(3600000, STILL_N) == 0);           /* a film: never */
    assert(run(170000, 0) == 0);                  /* shorter than 3 min, then a new window: no */
    assert(run(250, STILL_N) == 0);
    assert(run(200000, 20) == 0);                 /* clock and cursor do not break a still picture */
    assert(run(250, STILL_N / 10) == 0);          /* a small change does not hide the jump */
    assert(run(250, STILL_N / 2) == 1);           /* a big one does */
    assert(run(250, STILL_N / 2) == 0);           /* once */
    assert(run(295000, 0) == 0 && run(10000, 0) == 1);   /* nothing ever changes: at 5 min */
    assert(run(290000, 0) == 0);
    t += 60000; assert(run(250, STILL_N) == 0);   /* after a gap start over */
    puts("dp_still ok");
}
