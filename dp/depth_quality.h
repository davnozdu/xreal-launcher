#ifndef XREAL_DEPTH_QUALITY_H
#define XREAL_DEPTH_QUALITY_H
#include <math.h>
#include <string.h>

enum { DQ_W = 61, DQ_H = 35, DQ_SIZE = DQ_W * DQ_H };
struct depth_history {
    float shifts[DQ_SIZE];
    int valid;
};

/* Stable zero-parallax anchor across cuts. Avoid a frame-wise auto-convergence
 * adjustment which would move the entire scene with a foreground subject. */
static inline float depth_natural(float raw, int level)
{
    static const float peak[5] = {0,6,12,20,30};
    float x = raw / peak[level] - 0.32f;
    float d = x * peak[level] / (1.f + 0.55f*fabsf(x));
    return d < -4.f ? -4.f : d;
}

/* Cinema expands depth contrast through the middle of the range, with
 * a soft shoulder and a small negative offset for distant scenery. */
static inline float depth_profile(float raw, int level, int profile)
{
    if (profile == 2) return depth_natural(raw,level);
    if (profile != 3) return raw;
    static const float peak[5] = {0,6,12,20,30};
    float x = raw / peak[level] - 0.14f;
    float shift = peak[level] * (1.95f*x) / (1.f + 0.64f*fabsf(x));
    return shift < -4 ? -4 : shift > 30 ? 30 : shift;
}

/* Work in per-eye pixels. Quiet regions get a short low-pass filter, moving
 * edges track the new map, and cuts or changed settings discard history. */
static void depth_stabilize(struct depth_history *h, float *s, int level, float temporal, float spatial)
{
    float delta = 0;
    for (int i=0; i<DQ_SIZE; ++i) delta += fabsf(s[i] - h->shifts[i]);
    if (h->valid && delta < DQ_SIZE * (0.65f * level)) {
        for (int i=0; i<DQ_SIZE; ++i) {
            float d = s[i] - h->shifts[i];
            float gain = 1.f - temporal + fabsf(d) * (0.65f / level);
            if (gain < 1.f) s[i] = h->shifts[i] + gain*d;
        }
    }
    memcpy(h->shifts, s, sizeof h->shifts);
    h->valid = 1;
    /* A separable tent filter suppresses single-tile spikes before fitting.
     * Never feed the spatially blurred map back into the temporal filter. */
    if (spatial <= 0) return;
    float tmp[DQ_SIZE];
    for (int i=0; i<DQ_SIZE; ++i) {
        int x = i % DQ_W;
        tmp[i] = 0.25f * (s[i-(x>0)] + 2*s[i] + s[i+(x<DQ_W-1)]);
    }
    for (int i=0; i<DQ_SIZE; ++i)
        s[i] = (1.f-spatial)*s[i] + spatial*0.25f * (tmp[i<DQ_W ? i : i-DQ_W] + 2*tmp[i] +
                         tmp[i>=DQ_SIZE-DQ_W ? i : i+DQ_W]);
}

/* Symmetric slope limiter. Average the upper and lower envelopes so the
 * transition stays centred on the object instead of dragging behind it. */
static void depth_limit(float *s)
{
    float lo[DQ_SIZE], hi[DQ_SIZE];
    memcpy(lo,s,sizeof lo); memcpy(hi,s,sizeof hi);
    for (int pass=0; pass<2; ++pass) {
        int step = pass ? -1 : 1;
        for (int i=pass ? DQ_SIZE-1 : 0; i>=0 && i<DQ_SIZE; i+=step) {
            for (int k=0;k<2;k++) {
                int j = i-step*(k ? DQ_W : 1);
                if (j<0 || j>=DQ_SIZE || (!k && j/DQ_W!=i/DQ_W)) continue;
                if (lo[i]>lo[j]+3.5f) lo[i]=lo[j]+3.5f;
                if (hi[i]<hi[j]-3.5f) hi[i]=hi[j]-3.5f;
            }
        }
    }
    for (int i=0;i<DQ_SIZE;i++) s[i]=0.5f*(lo[i]+hi[i]);
}

/* The GDC maps display coordinates into source coordinates. Sample depth in
 * that same space, including head motion and zoom. Locally approximate the
 * continuous disparity field by a plane so a tile is not a rigid translation. */
static inline void depth_warp_plane(float *m, const float *s, int tile, float sign, float border)
{
    float x = 32.f * (tile % DQ_W) + 16.f;
    float y = 32.f * (tile / DQ_W) + 16.f;
    float w = m[6]*x + m[7]*y + m[8];
    if (!(fabsf(w) > 1e-6f)) return;
    float u = (m[0]*x + m[1]*y + m[2])/w;
    float v = (m[3]*x + m[4]*y + m[5])/w;
    if (!(u >= 0 && u < 1920 && v >= 0 && v < 1080)) return;
    const float sx = DQ_W/1920.f, sy = DQ_H/1080.f;
    float fx = u*sx - 0.5f, fy = v*sy - 0.5f;
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    if (fx > DQ_W-1) fx = DQ_W-1;
    if (fy > DQ_H-1) fy = DQ_H-1;
    int ix = (int)fx, iy = (int)fy;
    if (ix == DQ_W-1) --ix;
    if (iy == DQ_H-1) --iy;
    fx -= ix; fy -= iy;
    const float *p = s + iy*DQ_W + ix;
    float a = p[0], b = p[1], c = p[DQ_W], d = p[DQ_W+1];
    float top = a + fx*(b-a), bot = c + fx*(d-c);
    float shift = top + fy*(bot-top);
    float dx = ((b-a)*(1-fy)+(d-c)*fy)*sx, dy = (bot-top)*sy;
    /* Bound local stretch at silhouettes and avoid exposing the screen edge. */
    float slope = fabsf(dx) + fabsf(dy);
    if (slope > 0.14f) { dx *= 0.14f/slope; dy *= 0.14f/slope; }
    float margin = (u < 960 ? u : 1920-u) / (border > 0 ? border : 1.f);
    if (border > 0 && margin < 1) { shift *= margin; dx *= margin; dy *= margin; }
    float bias = shift - dx*u - dy*v;
    for (int j=0; j<3; ++j)
        m[j] += sign*(dx*m[j] + dy*m[j+3] + bias*m[j+6]);
}
#endif
