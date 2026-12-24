#include <assert.h>
#include <stdio.h>
#include "../dp/gray_lux.h"
static double luma(double lux, double e, double g) { double y = lux * e * g / GRAY_LUX_K + GRAY_BLACK; return y > 255 ? 255 : y; }
int main(void) {
    struct gray_state s = {0};
    double l = 0;
    for (int i = 0; i < 30; i++) l = gray_lux_step(&s, luma(3.7, 8, 3), 8, 3);
    assert(l > 3.6 && l < 3.8);
    for (int i = 0; i < 60; i++) {                       /* a single odd frame now and then: not a trace */
        l = i % 10 == 4 ? gray_lux_step(&s, 200, 1, 1) : gray_lux_step(&s, luma(3.7, 8, 3), 8, 3);
        assert(l > 3.6 && l < 3.8);
    }
    int n = 0;                                           /* lamp off: under the dark threshold within 1.5 s */
    while (l > 0.6) { l = gray_lux_step(&s, luma(0.3, 8, 3), 8, 3); assert(++n <= 9); }
    printf("off in %.1f s, ", n / 6.0);
    n = 0;                                               /* lamp on again */
    while (l < 3.0) { l = gray_lux_step(&s, luma(3.7, 8, 3), 8, 3); assert(++n <= 9); }
    printf("on in %.1f s, ", n / 6.0);
    double was = l; assert(gray_lux_step(&s, 50, 0, 3) == was);
    for (int i = 0; i < 30; i++) l = gray_lux_step(&s, 10, 33, 8);   /* black frame */
    assert(l > 0 && l < 0.1);
    puts("gray_lux ok"); return 0;
}
