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

/* Stability is set per depth map at 60 maps/s. Maps come at 20..60/s (rate cap, NPU
 * load), so the same setting smoothed three times less per second at 20/s. Keep the
 * smoothing per second: retention per map = setting^(dt * 60). */
static inline float depth_temporal_for_dt(float temporal, float dt_s)
{
    if (!(temporal > 0.f)) return 0.f;
    if (temporal >= 1.f) return 1.f;
    if (!(dt_s > 0.f)) return temporal;
    if (dt_s < 1.f/120) dt_s = 1.f/120;
    if (dt_s > 0.1f) dt_s = 0.1f;
    return powf(temporal, dt_s * 60.f);
}

/* Comfort limit, per-eye pixels against the screen plane. The One Pro shows about
 * 38 px per degree; 30 px per eye (BOOST) is about 1.5 degrees of disparity, beyond the
 * usual 1 degree comfort zone. Linear up to 18 px (STRONG keeps its peak), then a
 * soft shoulder that never passes 22 px (about 1.1 degrees). */
#define DEPTH_COMFORT_KNEE 18.f
#define DEPTH_COMFORT_MAX 22.f
static inline float depth_comfort(float v)
{
    float a = fabsf(v);
    if (a <= DEPTH_COMFORT_KNEE) return v;
    const float room = DEPTH_COMFORT_MAX - DEPTH_COMFORT_KNEE;
    float c = DEPTH_COMFORT_KNEE + room * tanhf((a - DEPTH_COMFORT_KNEE) / room);
    return v < 0 ? -c : c;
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

static inline float depth_grid_sample(const float *s, float x, float y)
{
    if (x < 0.f) x = 0.f;
    if (y < 0.f) y = 0.f;
    if (x > DQ_W-1) x = DQ_W-1;
    if (y > DQ_H-1) y = DQ_H-1;
    int ix = (int)x, iy = (int)y;
    if (ix >= DQ_W-1) ix = DQ_W-2;
    if (iy >= DQ_H-1) iy = DQ_H-2;
    float fx = x-ix, fy = y-iy;
    const float *p = s + iy*DQ_W + ix;
    float top = p[0] + fx*(p[1]-p[0]);
    float bot = p[DQ_W] + fx*(p[DQ_W+1]-p[DQ_W]);
    return top + fy*(bot-top);
}

/* The GDC maps display coordinates into source coordinates. Sample depth in
 * that same space, including head motion and zoom. Locally approximate the
 * continuous disparity field by a plane so a tile is not a rigid translation. */
static inline void depth_warp_plane(float *m, const float *s, int tile, float sign, float border)
{
    /* The 61x35 GDC grid spans the full 1920x1080 frame. Its cell centers
     * are not on a fixed 32 px lattice: vertical pitch is 1080/35 ~= 30.86 px.
     * Using 32 px accumulated ~38 px of vertical drift at the bottom edge. */
    float x = ((float)(tile % DQ_W) + 0.5f) * (1920.f / DQ_W);
    float y = ((float)(tile / DQ_W) + 0.5f) * (1080.f / DQ_H);
    float w = m[6]*x + m[7]*y + m[8];
    if (!(fabsf(w) > 1e-6f)) return;
    float u = (m[0]*x + m[1]*y + m[2])/w;
    float v = (m[3]*x + m[4]*y + m[5])/w;
    if (!(u >= 0 && u < 1920 && v >= 0 && v < 1080)) return;
    const float sx = DQ_W/1920.f, sy = DQ_H/1080.f;
    float fx = u*sx - 0.5f, fy = v*sy - 0.5f;
    float shift = depth_grid_sample(s,fx,fy);
    /* Use centered differences. Forward-only gradients made neighboring GDC
     * cells disagree at hard depth edges, showing up as waves after cuts. */
    float gx = fx < 0.5f ? depth_grid_sample(s,fx+1.f,fy)-shift :
               fx > DQ_W-1.5f ? shift-depth_grid_sample(s,fx-1.f,fy) :
               depth_grid_sample(s,fx+0.5f,fy)-depth_grid_sample(s,fx-0.5f,fy);
    float gy = fy < 0.5f ? depth_grid_sample(s,fx,fy+1.f)-shift :
               fy > DQ_H-1.5f ? shift-depth_grid_sample(s,fx,fy-1.f) :
               depth_grid_sample(s,fx,fy+0.5f)-depth_grid_sample(s,fx,fy-0.5f);
    float dx = gx*sx, dy = gy*sy;
    /* Bound local stretch at silhouettes and avoid exposing the screen edge. */
    float slope = fabsf(dx) + fabsf(dy);
    if (slope > 0.14f) { dx *= 0.14f/slope; dy *= 0.14f/slope; }
    float margin = (u < 960 ? u : 1920-u) / (border > 0 ? border : 1.f);
    if (border > 0 && margin < 1) { shift *= margin; dx *= margin; dy *= margin; }
    float bias = shift - dx*u - dy*v;
    for (int j=0; j<3; ++j)
        m[j] += sign*(dx*m[j] + dy*m[j+3] + bias*m[j+6]);
}

/* Near-side slope limiter. A near object keeps its whole depth and stays rigid; the
 * transition lies in the background next to it. The symmetric limiter averaged both
 * sides, so objects narrower than about 10 cells lost most of their depth. */
#define DEPTH_NEAR_SLOPE 6.f    /* px per 32 px cell: no fold, stretch below 1.6 */
static void depth_limit_near(float *s)
{
    for (int pass=0; pass<2; ++pass) {
        int step = pass ? -1 : 1;
        for (int i=pass ? DQ_SIZE-1 : 0; i>=0 && i<DQ_SIZE; i+=step) {
            for (int k=0;k<2;k++) {
                int j = i-step*(k ? DQ_W : 1);
                if (j<0 || j>=DQ_SIZE || (!k && j/DQ_W!=i/DQ_W)) continue;
                if (s[i]<s[j]-DEPTH_NEAR_SLOPE) s[i]=s[j]-DEPTH_NEAR_SLOPE;
            }
        }
    }
}

static void depth_soften(float *s, float spatial)
{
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

/* The GDC mesh has 61x35 VERTICES 32 px apart, each with its own lens-corrected position
 * and its own matrix (Pilot's captured tables change the matrix every 61 entries, and the
 * weight table is a 32x32 barycentric table). So depth is taken where the vertex really
 * lands in the source. The plane through the next vertices keeps neighbouring cells
 * continuous even if the hardware used one matrix for a whole cell. */
static void depth_warp_mesh(float *table, const float *mesh, const float *s, float sign, float border)
{
    static __thread float u[DQ_SIZE], v[DQ_SIZE], f[DQ_SIZE];
    for (int i=0; i<DQ_SIZE; ++i) {
        const float *m = table + 9*i;
        float x = mesh[2*i], y = mesh[2*i+1], w = m[6]*x + m[7]*y + m[8];
        if (!(fabsf(w) > 1e-6f)) { u[i] = v[i] = -1.f; f[i] = 0; continue; }
        u[i] = (m[0]*x + m[1]*y + m[2])/w;
        v[i] = (m[3]*x + m[4]*y + m[5])/w;
        float d = depth_grid_sample(s, u[i]*(DQ_W/1920.f)-0.5f, v[i]*(DQ_H/1080.f)-0.5f);
        float margin = u[i] < 960 ? u[i] : 1920-u[i];
        if (!(margin > 0)) d = 0;
        else if (margin < border) d *= margin/border;
        f[i] = d;
    }
    for (int i=0; i<DQ_SIZE; ++i) {
        int a = i % DQ_W < DQ_W-1 ? i+1 : i-1, b = i < DQ_SIZE-DQ_W ? i+DQ_W : i-DQ_W;
        float du = u[a]-u[i], dv = v[b]-v[i], dx = 0, dy = 0;
        if (fabsf(du) > 1.f) dx = (f[a]-f[i])/du;
        if (fabsf(dv) > 1.f) dy = (f[b]-f[i])/dv;
        float bias = f[i] - dx*u[i] - dy*v[i], *m = table + 9*i;
        for (int j=0; j<3; ++j)
            m[j] += sign*(dx*m[j] + dy*m[j+3] + bias*m[j+6]);
    }
}
#endif
