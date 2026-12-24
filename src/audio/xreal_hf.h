/* Keeps the highs of the host sound down: a shelf from ~3.5 kHz plus a peak limiter on that band.
 * One gain for both ears, so the image does not move. No delay. */
#ifndef XREAL_HF_H
#define XREAL_HF_H
#include <stdint.h>
#define HF_FLAG "/usrdata/opt/var/hf-limit" /* one digit, 0..3; missing = 0 = untouched */

struct xreal_hf { float z1[2], z2[2], l1[2], l2[2], env, gain; int on; };

static void hf_process(struct xreal_hf *h, int32_t *pcm, long frames, int level) {
  static const float shelf[4] = {1.0f, 0.63f, 0.40f, 0.25f};       /* 0, -4, -8, -12 dB */
  static const float peak[4] = {1e9f, 0.100f, 0.050f, 0.025f};     /* band peak after it: -20, -26, -32 dBFS */
  /* Linkwitz-Riley, 2nd order, 3.5 kHz at 48 kHz: the low band and the inverted high band are in
   * phase everywhere, so turning one down never makes a bump or a hole at the joint. */
  const float hb = 0.65759121f, lb = 0.03575125f, a1 = -1.24367992f, a2 = 0.38668494f;
  if (level < 0 || level > 3) level = 0;
  if (!h->on) {
    if (!level) return;   /* never asked for: not a bit changed */
    h->on = 1; h->gain = 1;
  }                       /* later level 0 = both bands at full level, no click on switching */
  for (long i = 0; i < frames; i++) {
    float hp[2], lp[2], mag = 0;
    for (int c = 0; c < 2; c++) {
      float x = pcm[2*i+c] * (1.0f/2147483648.0f);
      float y = hb*x + h->z1[c];
      h->z1[c] = -2*hb*x - a1*y + h->z2[c];
      h->z2[c] = hb*x - a2*y;
      float l = lb*x + h->l1[c];
      h->l1[c] = 2*lb*x - a1*l + h->l2[c];
      h->l2[c] = lb*x - a2*l;
      lp[c] = l;
      hp[c] = y;
      if (y < 0) y = -y;
      if (y > mag) mag = y;
    }
    h->env = mag > h->env ? mag : h->env * 0.99974f + 1e-12f;       /* ~80 ms release */
    float want = shelf[level];
    if (h->env * want > peak[level]) want = peak[level] / h->env;
    h->gain += (want - h->gain) * (want < h->gain ? 0.08f : 0.002f); /* 0.25 ms down, 10 ms up */
    for (int c = 0; c < 2; c++) {
      int64_t v = (int64_t)((lp[c] - h->gain * hp[c]) * 2147483648.0f);
      pcm[2*i+c] = v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : (int32_t)v;
    }
  }
}
#endif
