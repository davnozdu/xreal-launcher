#include <assert.h>
#include <stdio.h>
#include "../dp/dp_pos.h"
int main(void) {
    double I[9] = {1,0,0, 0,1,0, 0,0,1}, x, y, k;           /* X right, Y gaze, Z up */
    double z[3] = {0}; x = 1000; y = 500; k = pos_parallax(z, I, 4, 1, 2486, 960, 540, &x, &y); assert(k == 1 && x == 1000 && y == 500);
    double r[3] = {0.1, 0, 0}; x = 960; y = 540; pos_parallax(r, I, 4, 1, 2486, 960, 540, &x, &y); assert(fabs(x - 960 - 62.15) < .1 && y == 540);
    double u[3] = {0, 0, 0.1}; x = 960; y = 540; pos_parallax(u, I, 4, 1, 2486, 960, 540, &x, &y); assert(x == 960 && y < 540);
    double g[3] = {0, 0.4, 0}; x = 1960; y = 540; k = pos_parallax(g, I, 4, 1, 2486, 960, 540, &x, &y); assert(fabs(k - .9) < 1e-9 && fabs(x - 1860) < 1e-6);
    /* geometry: head turned by a and moved; compare with a real ray against the plane */
    { double a = 0.2, e[3] = {0.15, 0.3, 0}, f = 2486, d = 4; x = 960 + f * tan(a); y = 540; pos_parallax(e, I, d, 1, f, 960, 540, &x, &y);
      double hit = e[0] + (d - e[1]) * tan(a); assert(fabs((x - 960) - hit * f / d) < 1e-6); }
    /* writer: tracker world turned 90 deg about the vertical against phost's */
    { struct pos_track t = {0}; double c = sqrt(.5); float q6[4] = {0,0,0,1}, qh[4] = {0,(float)c,0,(float)c}, p[3] = {0};
      assert(!pos_track_step(&t, p, q6, qh, .01)); for (int i = 1; i <= 100; i++) { p[0] = i * .001f; assert(!pos_track_step(&t, p, q6, qh, .01)); }
      assert(fabs(t.p[0]) < 1e-6 && fabs(t.p[2] + .1) < 1e-6);
      p[0] = 5; assert(pos_track_step(&t, p, q6, qh, .01) == -1); }
    { struct pos_track t = {0}; float q[4] = {0,0,0,1}, p[3] = {0}; int i, bad = 0; pos_track_step(&t, p, q, q, .01);
      for (i = 0; i < 500 && !bad; i++) { p[0] += .035f + i * .001f; bad = pos_track_step(&t, p, q, q, .01); } assert(bad && fabs(t.p[0]) < 1.5); p[0] = NAN; assert(pos_track_step(&t, p, q, q, .01) == -1); }
    /* reader: no step above 1.5 m/s in any event */
    { struct pos_view v = {0}; float p[3] = {5, 5, 5}; double prev = 0, mx = 0;
      for (int i = 0; i < 3000; i++) { uint32_t ep = i > 1500; int ok = !(i > 900 && i < 1200); if (i == 100) p[0] += .3f; if (i == 1501) p[0] = -7;
          pos_view_step(&v, p, ok, ep, i == 600, 1 / 120.); double s = fabs(v.e[0] - prev); if (s > mx) mx = s; prev = v.e[0];
          if (i == 0) assert(v.e[0] == 0); if (i == 590) assert(v.e[0] > .25 && v.e[0] < .3); if (i == 890) assert(fabs(v.e[0]) < 1e-3); }
      assert(mx <= 1.5 / 120 + 1e-9); }
    /* measured on the table 2026-12-24: the tracker crept 0.26 mm/s; an hour of it must not carry
     * the screen away, yet a lean must still be answered in full */
    { struct pos_view v = {0}; float p[3] = {0}; double x = 0;
      for (int i = 0; i < 3600 * 120; i++) { x += .00026 / 120; p[0] = (float)x; pos_view_step(&v, p, 1, 1, i == 0, 1 / 120.); }
      printf("creep after 1 h: %.1f mm\n", v.e[0] * 1e3); assert(fabs(v.e[0]) < .01);
      double b = v.e[0]; p[0] += .2f; for (int i = 0; i < 120; i++) pos_view_step(&v, p, 1, 1, 0, 1 / 120.);
      printf("lean of 200 mm after 1 s: %.0f mm\n", (v.e[0] - b) * 1e3); assert(v.e[0] - b > .19); }
    puts("dp_pos ok"); return 0;
}
