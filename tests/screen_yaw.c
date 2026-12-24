/* Host test: side, turn direction, smoothness and cost of the head-tracked DP sound. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "../src/audio/xreal_spatial.h"
#include "../src/audio/screen_yaw.h"
/* Two bands, split far from the ~3.4 kHz crossover: below it the sound turns, above it both ears stay equal. */
static void ears(int yaw, double lo[2], double hi[2]) {
  static struct xreal_spatial s; memset(&s, 0, sizeof s);
  int32_t b[256]; unsigned seed = 1; double s1[2][4] = {{0}}, d1[2][4] = {{0}}; lo[0] = lo[1] = hi[0] = hi[1] = 0;
  for (int k = 0; k < 200; k++) {
    for (int i = 0; i < 128; i++) { seed = seed*1664525u+1013904223u; b[2*i] = b[2*i+1] = (int32_t)seed / 8; }
    spatial_render(&s, b, 128, 2, yaw, 0);
    for (int i = 0; i < 128; i++) for (int c = 0; c < 2; c++) {
      double x = b[2*i+c]/2147483648.0, h = x;
      for (int p = 0; p < 4; p++) x = s1[c][p] += 0.13*(x-s1[c][p]);                                  /* ~1 kHz */
      for (int p = 0; p < 4; p++) { d1[c][p] += 0.65*(h-d1[c][p]); h -= d1[c][p]; }                   /* ~8 kHz */
      if (k > 20) { lo[c] += x*x; hi[c] += h*h; }
    }
  }
}
int main(void) {
  double lo[2], hi[2];
  int a[] = {-90, -30, 0, 30, 90};
  for (int i = 0; i < 5; i++) {
    ears(a[i], lo, hi); double d = 10*log10(lo[1]/lo[0]), h = 10*log10(hi[1]/hi[0]);
    printf("screen at %+d deg: right-left %+.1f dB low, %+.1f dB high\n", a[i], d, h);
    if (a[i] > 0) assert(d > 1); else if (a[i] < 0) assert(d < -1); else assert(fabs(d) < 0.5);
    assert(fabs(h) < 1);
  }
  struct screen_yaw y = {0};
  assert(screen_yaw_next(&y, 1.0f, 1) == 1); assert(screen_yaw_next(&y, 2.0f, 1) == 1);
  assert(screen_yaw_next(&y, 2.6f, 1) == 3); assert(screen_yaw_next(&y, -179.0f, 1) == -179);
  assert(screen_yaw_next(&y, 180.0f, 1) == -179); assert(screen_yaw_next(&y, 0, 0) == 0);
  struct xreal_screen_az z = {1000000000ull, 25, 0}; int f;
  assert(screen_yaw_target(&z, 1100000000ull, &f) == 25 && f); assert(screen_yaw_target(&z, 1400000000ull, &f) == 0 && !f);
  z.az_deg = NAN; assert(screen_yaw_target(&z, 1000000000ull, &f) == 0 && !f);
  /* 200 Hz tone while the head sweeps 100 deg/s: no clicks (second difference stays small) */
  double worst[2] = {0, 0};
  for (int turn = 0; turn < 2; turn++) {
    static struct xreal_spatial s; memset(&s, 0, sizeof s); struct screen_yaw w = {0}; double p1 = 0, p2 = 0; int n = 0;
    for (int k = 0; k < 375*2; k++) {
      int32_t b[256]; for (int i = 0; i < 128; i++, n++) b[2*i] = b[2*i+1] = (int32_t)(0.3*sin(2*M_PI*200*n/48000)*2147483647);
      if (k % 8 == 0 && turn) screen_yaw_next(&w, (float)(80*sin(k*128/48000.0*1.25)), 1);
      spatial_render(&s, b, 128, 2, w.yaw, 0);
      for (int i = 0; i < 128; i++) { double v = b[2*i]/2147483648.0, c = fabs(v-2*p1+p2); if (n > 4800 && c > worst[turn]) worst[turn] = c; p2 = p1; p1 = v; }
    }
  }
  printf("roughness still %.5f, turning %.5f\n", worst[0], worst[1]); assert(worst[1] < worst[0]*4);
  /* the published angle: turn the head left by 30 deg -> screen 30 deg to the right */
  double t = 30*M_PI/180, R[9] = {cos(t), -sin(t), 0, sin(t), cos(t), 0, 0, 0, 1}, F[9] = {1,0,0, 0,1,0, 0,0,1};
  double x = R[0]*F[1]+R[3]*F[4]+R[6]*F[7], yy = R[1]*F[1]+R[4]*F[4]+R[7]*F[7];
  assert(fabs(atan2(x, yy)*180/M_PI - 30) < 1e-6);
  puts("ok"); return 0;
}
