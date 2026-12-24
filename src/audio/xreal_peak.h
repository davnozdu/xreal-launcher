/* Peak limiter over the whole band of the host sound: loud peaks are turned down smoothly, 2 ms
 * ahead, both ears by the same gain. Quiet sound is not touched. */
#ifndef XREAL_PEAK_H
#define XREAL_PEAK_H
#include <stdint.h>
#define PEAK_FLAG "/usrdata/opt/var/peak-limit" /* one digit, 0..3; missing = 0 = untouched */
enum { PEAK_AHEAD = 96 };

struct xreal_peak { int32_t delay[PEAK_AHEAD][2]; float cut[PEAK_AHEAD]; double sum; float held; int pos, hold, on; };

static void peak_process(struct xreal_peak *p, int32_t *pcm, long frames, int level) {
  static const float ceiling[4] = {1.0f, 0.50f, 0.32f, 0.20f}; /* 0, -6, -10, -14 dBFS */
  if (level < 0 || level > 3) level = 0;
  if (!p->on) {
    if (!level) return;
    p->on = 1;
  }
  const float top = ceiling[level];
  for (long i = 0; i < frames; i++) {
    float l = pcm[2*i] * (1.0f/2147483648.0f), r = pcm[2*i+1] * (1.0f/2147483648.0f);
    if (l < 0) l = -l;
    if (r < 0) r = -r;
    float m = l > r ? l : r, need = m > top ? 1.0f - top/m : 0;
    if (need >= p->held) { p->held = need; p->hold = PEAK_AHEAD + 960; } /* 20 ms after the peak */
    else if (p->hold) p->hold--;
    else { p->held *= 0.99986f; if (p->held < need) p->held = need; if (p->held < 1e-6f) p->held = 0; } /* ~150 ms */
    int32_t dl = p->delay[p->pos][0], dr = p->delay[p->pos][1];
    p->delay[p->pos][0] = pcm[2*i]; p->delay[p->pos][1] = pcm[2*i+1];
    p->sum += (double)p->held - p->cut[p->pos];
    p->cut[p->pos] = p->held;
    if (++p->pos == PEAK_AHEAD) { /* start the sum afresh: rounding never piles up */
      p->pos = 0; p->sum = 0;
      for (int k = 0; k < PEAK_AHEAD; k++) p->sum += p->cut[k];
    }
    double g = 1.0 - p->sum / PEAK_AHEAD;
    if (g > 1) g = 1;
    pcm[2*i] = (int32_t)(dl * g);
    pcm[2*i+1] = (int32_t)(dr * g);
  }
}
#endif
