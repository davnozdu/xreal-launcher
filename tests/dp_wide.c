#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../dp/dp_wide.h"
int main(void) {
    assert(wide_is(1, 2560, 1080) && wide_is(2, 3840, 1080) && wide_is(3, 1920, 2160));
    assert(!wide_is(0, 3840, 1080) && !wide_is(2, 1920, 1080) && !wide_is(1, 64, 36) && !wide_is(1, 1280, 720));
    const double m = 2486;
    double x = 960, y = 540; wide_bend(960, 540, m, 0, &x, &y); assert(x == 960 && y == 540);
    for (double d = -60; d <= 60; d += 5) {               /* equal turns = equal steps, height independent of the turn */
        double r = d * M_PI / 180, v = 0.1;
        x = 960 + m * tan(r); y = 540 + m * tan(v) / cos(r); wide_bend(960, 540, m, 0, &x, &y);
        assert(fabs(x - (960 + m * r)) < 1e-6 && fabs(y - (540 + m * tan(v))) < 1e-6);
        y = 540 + m * tan(r); x = 960 + m * tan(v) / cos(r); wide_bend(960, 540, m, 1, &x, &y);
        assert(fabs(y - (540 + m * r)) < 1e-6 && fabs(x - (960 + m * tan(v))) < 1e-6);
    }
    for (int c = 1; c <= 2; c++) {                        /* whole picture inside the panel, its margin kept */
        double T[9]; mini_T(c, T);
        double l = -T[2] / T[0], r = (1920 - T[2]) / T[0], t = -T[5] / T[4], b = (1080 - T[5]) / T[4];
        assert(fabs(t - 40) < 1e-9 && fabs(r - l - 864) < 1e-9 && fabs(b - t - 486) < 1e-9);
        assert(fabs((c == 1 ? l : 1920 - r) - 40) < 1e-9);
    }
    int a, b, pa = -100, pb = -100;
    for (int l = 1; l < NIGHT_LEVELS; l++) { a = -18; b = -19; night_ct(l, &a, &b); assert(a > pa && b > pb); pa = a; pb = b; }
    a = -18; b = -19; night_ct(0, &a, &b); assert(a == -18 && b == -19); night_ct(9, &a, &b); assert(a == -18);
    a = 32; b = 28; night_ct(1, &a, &b); assert(a == 32 && b == 28);
    puts("dp_wide ok"); return 0;
}
