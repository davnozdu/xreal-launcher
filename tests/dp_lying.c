#include <assert.h>
#include <stdio.h>
#include "../dp/dp_lying.h"
#define D (M_PI / 180)
static struct lying s;
/* seconds until the state changes, -1 = not within lim */
static double run(double elev, double roll, double y, int ok, double lim) {
    for (double t = 0; t < lim; t += 1 / 120.0) if (lying_step(&s, sin(elev * D), sin(roll * D), y, ok, 1, 1 / 120.0)) return t;
    return -1;
}
int main(void) {
    assert(run(10, 5, 0, 1, 60) < 0 && !s.on);          /* sitting */
    assert(run(28, 5, 0, 1, 60) < 0 && !s.on);          /* leaning back in a chair */
    assert(run(50, 0, 0, 1, 1) < 0 && run(5, 0, 0, 1, 5) < 0 && !s.on);   /* a glance at the ceiling */
    double t = run(55, 3, -.5, 1, 5); assert(t > 1.4 && t < 1.6 && s.on);
    assert(run(55, 3, -.5, 1, 60) < 0 && s.on);
    assert(run(5, 0, -.48, 1, 7) < 0 && run(55, 0, -.5, 1, 20) < 0 && s.on);  /* a look at the laptop */
    t = run(5, 0, -.1, 1, 5); assert(t > .6 && t < .8 && !s.on);              /* sat up */
    assert(run(5, 80, -.5, 1, 5) > 0 && s.on);          /* on the side, gaze level */
    assert(run(5, 80, -.5, 1, 60) < 0 && s.on);
    t = run(5, 0, 0, 0, 20); assert(t > 7.9 && t < 8.1 && !s.on);             /* sat up, no camera */
    assert(run(-50, 0, 0, 1, 30) < 0 && !s.on);         /* looking down at a desk */
    assert(lying_hold(0, 0, 0, 0) == 0 && lying_hold(20 * D, 10 * D, 0, 0) == 0);
    assert(lying_hold(30 * D, 0, 0, 0) == 5 && lying_hold(30 * D, 0, 22 * D, 0) == 0);
    assert(lying_hold(0, 20 * D, 0, 0) == 5 && lying_hold(0, -20 * D, 0, 0) == 5 && lying_hold(0, -40 * D, 0, 0) == 20);
    puts("dp_lying ok"); return 0;
}
