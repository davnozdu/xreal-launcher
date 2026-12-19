/* depth3d.c - Pilot's mono-depth NPU model + full-res per-pixel stereo warp for dpgdc.
 *
 * Supports both vendor models extracted from Pilot:
 *   model 0 = new Pro+ Pilot 2.0: int8 output 480x272 (mono_depth_heavy, FeatureFusionV4)
 *   model 1 = old One Pro Pilot 1.9.1: fp32 output 480x272 (orgGradientLoss)
 *
 * The caller passes source YUV420P planes (CPU mapped) and two packed YUV420P
 * output buffers (1920x1080: Y, U, V contiguous) that are fed to the GDC as
 * separate left/right eye frames.
 */
#define _GNU_SOURCE
#include "depth3d.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <arm_neon.h>

#define DEPTH_W 480
#define DEPTH_H 272

struct npu_buf {
    uint64_t phy;
    uint64_t virt;
    uint32_t size;
    uint32_t pad;
    uint8_t  tail[8];
};

struct npu_model_param {
    uint16_t id;
    uint8_t  pad0[2];
    uint32_t unk4;
    uint32_t unk8;
    uint32_t unkc;
    uint8_t  pad1[0x118 - 0x10];
    char    *path;
    uint8_t  pad2[0x128 - 0x120];
};

struct npu_api {
    int (*set_security)(int);
    void *(*load_model)(void *);
    void (*unload_model)(void *);
    int (*free_buf)(struct npu_buf *);
    int (*input_num)(void *);
    int (*output_num)(void *);
    uint32_t (*input_size)(void *);
    uint32_t (*output_size)(void *);
    int (*runtime_size)(void *, uint32_t *);
    int (*malloc_cached)(const char *, struct npu_buf *);
    int (*malloc_buf)(const char *, struct npu_buf *);
    int (*flush)(struct npu_buf *);
    int (*invalidate)(struct npu_buf *);
    int (*set_runtime)(void *, void *, uint64_t);
    int (*in_addr)(void *, struct npu_buf *, const char *, uint32_t, uint64_t *);
    int (*out_addr)(void *, struct npu_buf *, const char *, uint32_t, uint64_t *);
    int (*forward)(void *, void *, struct npu_buf *, struct npu_buf *, int, int);
};

struct depth3d {
    int model;          /* 0 new int8, 1 old fp32 */
    void *lib;
    struct npu_api api;
    void *handle;
    struct npu_buf in_buf, out_buf, rt_buf;
    uint32_t in_size, out_size, rt_size;
    uint8_t *in_ptr;
    uint8_t *out_ptr;
    void *model_mem;
    int64_t forward_us;
    /* DP sources repeat frames (24p film on a 60/120 Hz link). An unchanged NPU input
     * gives the same output, so the forward pass is skipped and the last output reused. */
    int have_prev, same_input, have_out, dmap_invert, reused;
    uint8_t prev_in[DEPTH_W * DEPTH_H * 3 / 2];
    uint8_t dmap[DEPTH_W * DEPTH_H];
    uint8_t dmap2[DEPTH_W * DEPTH_H];
};

static void *load_sym(void *lib, const char *name)
{
    void *p = dlsym(lib, name);
    if (!p) fprintf(stderr, "depth3d: missing %s\n", name);
    return p;
}

struct depth3d *depth3d_open(int model)
{
    const char *path = model ? "/usrdata/opt/3d/old/mono_depth_heavy.npubin"
                             : "/usrdata/opt/3d/new/mono_depth_heavy.npubin";
    struct depth3d *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->model = model;
    c->lib = dlopen("libmpi_npu.so", RTLD_NOW | RTLD_GLOBAL);
    if (!c->lib) c->lib = dlopen("/usr/lib/libmpi_npu.so", RTLD_NOW | RTLD_GLOBAL);
    if (!c->lib) { fprintf(stderr, "depth3d: no libmpi_npu: %s\n", dlerror()); free(c); return NULL; }
    struct npu_api *a = &c->api;
#define L(f, n) do { *(void **)(&a->f) = load_sym(c->lib, n); if (!a->f) goto fail; } while (0)
    L(set_security, "AR_MPI_NPU_SetSecurity");
    L(load_model, "AR_MPI_NPU_LoadModel");
    L(unload_model, "AR_MPI_NPU_UnloadModel");
    L(free_buf, "AR_MPI_NPU_FreeBuff");
    L(input_num, "AR_MPI_NPU_GetInputTensorNum");
    L(output_num, "AR_MPI_NPU_GetOutputTensorNum");
    L(input_size, "AR_MPI_NPU_GetInputBuffSize");
    L(output_size, "AR_MPI_NPU_GetOutputBuffSize");
    L(runtime_size, "AR_MPI_NPU_GetRuntimeSize");
    L(malloc_cached, "AR_MPI_NPU_MallocCachedBuff");
    L(malloc_buf, "AR_MPI_NPU_MallocBuff");
    L(flush, "AR_MPI_NPU_FlushCachedBuff");
    L(invalidate, "AR_MPI_NPU_InvalidCachedBuff");
    L(set_runtime, "AR_MPI_NPU_SetRuntimeBuffer");
    L(in_addr, "AR_MPI_NPU_GetInputTensorAddrByName");
    L(out_addr, "AR_MPI_NPU_GetOutputTensorAddrByName");
    L(forward, "AR_MPI_NPU_Forward");
#undef L
    /* AR_MPI_NPU_LoadModel takes the model in memory at param+0x118 (not a path) */
    FILE *mf = fopen(path, "rb");
    if (!mf) { fprintf(stderr, "depth3d: cannot open %s\n", path); goto fail; }
    fseek(mf, 0, SEEK_END);
    long msz = ftell(mf);
    fseek(mf, 0, SEEK_SET);
    if (msz <= 0 || msz > 64 * 1024 * 1024) { fclose(mf); goto fail; }
    c->model_mem = malloc((size_t)msz);
    if (!c->model_mem) { fclose(mf); goto fail; }
    if (fread(c->model_mem, 1, (size_t)msz, mf) != (size_t)msz) { fclose(mf); goto fail; }
    fclose(mf);

    struct npu_model_param p;
    memset(&p, 0, sizeof p);
    p.id = 1;
    p.unk8 = 1;
    p.path = (char *)c->model_mem;
    (void)a->set_security(0);
    c->handle = a->load_model(&p);
    if (!c->handle) { fprintf(stderr, "depth3d: LoadModel failed (%s)\n", path); goto fail; }
    if (a->input_num(c->handle) < 1 || a->output_num(c->handle) < 1) goto fail;
    c->in_size = a->input_size(c->handle);
    c->out_size = a->output_size(c->handle);
    if (!c->in_size || !c->out_size) goto fail;
    c->in_buf.size = c->in_size;
    c->out_buf.size = c->out_size;
    if (a->malloc_cached("d3d_in", &c->in_buf) || !c->in_buf.virt) goto fail;
    if (a->malloc_cached("d3d_out", &c->out_buf) || !c->out_buf.virt) goto fail;
    c->rt_size = 0;
    if (a->runtime_size(c->handle, &c->rt_size) || !c->rt_size) goto fail;
    c->rt_buf.size = c->rt_size;
    if (a->malloc_buf("d3d_rt", &c->rt_buf) || !c->rt_buf.virt) goto fail;
    memset((void *)(uintptr_t)c->rt_buf.virt, 0, c->rt_size);
    if (a->set_runtime(c->handle, (void *)(uintptr_t)c->rt_buf.virt, c->rt_buf.phy)) goto fail;
    uint64_t ad[2] = {0, 0};
    if (a->in_addr(c->handle, &c->in_buf, "inputs", 0, ad) || !ad[1]) goto fail;
    c->in_ptr = (uint8_t *)(uintptr_t)ad[1];
    ad[0] = ad[1] = 0;
    if (a->out_addr(c->handle, &c->out_buf, "outputs", 0, ad) || !ad[1]) goto fail;
    c->out_ptr = (uint8_t *)(uintptr_t)ad[1];
    const size_t pixels = DEPTH_W * DEPTH_H;
    uint64_t in_off = (uintptr_t)c->in_ptr - c->in_buf.virt;
    uint64_t out_off = (uintptr_t)c->out_ptr - c->out_buf.virt;
    if (in_off > c->in_size || pixels * 3 / 2 > c->in_size - in_off ||
        out_off > c->out_size || pixels * (model ? sizeof(float) : 1) > c->out_size - out_off)
        goto fail;
    printf("depth3d: model %s ready in=%u out=%u\n", model ? "OLD" : "NEW", c->in_size, c->out_size);
    return c;
fail:
    fprintf(stderr, "depth3d: init failed (%s)\n", path);
    depth3d_close(c);
    return NULL;
}

void depth3d_close(struct depth3d *c)
{
    if (!c) return;
    if (c->handle && c->api.unload_model) c->api.unload_model(c->handle);
    if (c->api.free_buf) {
        if (c->in_buf.virt) c->api.free_buf(&c->in_buf);
        if (c->out_buf.virt) c->api.free_buf(&c->out_buf);
        if (c->rt_buf.virt) c->api.free_buf(&c->rt_buf);
    }
    if (c->lib) dlclose(c->lib);
    free(c->model_mem);
    free(c);
}

/* ---- source frame -> 480x272 planar YUV420 input ---------------------- */
static void downscale(struct depth3d *c, const uint8_t *y, const uint8_t *u, const uint8_t *v,
                      int ys, int us, int vs, int w, int h)
{
    uint8_t *dy = c->in_ptr;
    uint8_t *du = dy + DEPTH_W * DEPTH_H;
    uint8_t *dv = du + DEPTH_W * DEPTH_H / 4;
    for (int yy = 0; yy < DEPTH_H; yy++) {
        int sy0 = (int)(((int64_t)yy * h) / DEPTH_H);
        if (sy0 > h - 1) sy0 = h - 1;
        int sy3 = sy0 + 3; if (sy3 >= h) sy3 = h - 1;
        int sxc = sy0 >> 1; if (sxc > h / 2 - 1) sxc = h / 2 - 1;
        const uint8_t *r0 = y + (size_t)sy0 * ys;
        const uint8_t *r1 = y + (size_t)(sy0 + 1 <= sy3 ? sy0 + 1 : sy3) * ys;
        const uint8_t *r2 = y + (size_t)(sy0 + 2 <= sy3 ? sy0 + 2 : sy3) * ys;
        const uint8_t *r3 = y + (size_t)sy3 * ys;
        uint8_t *oy = dy + yy * DEPTH_W;
        for (int xx = 0; xx < DEPTH_W; xx += 8) {
            int sx = xx * 4;
            for (int half = 0; half < 2; half++) {
                int off = sx + half * 16;
                uint8x16_t a0 = vld1q_u8(r0 + off), a1 = vld1q_u8(r1 + off);
                uint8x16_t a2 = vld1q_u8(r2 + off), a3 = vld1q_u8(r3 + off);
                uint16x8_t lo = vaddq_u16(vaddq_u16(vmovl_u8(vget_low_u8(a0)), vmovl_u8(vget_low_u8(a1))),
                                           vaddq_u16(vmovl_u8(vget_low_u8(a2)), vmovl_u8(vget_low_u8(a3))));
                uint16x8_t hi = vaddq_u16(vaddq_u16(vmovl_u8(vget_high_u8(a0)), vmovl_u8(vget_high_u8(a1))),
                                           vaddq_u16(vmovl_u8(vget_high_u8(a2)), vmovl_u8(vget_high_u8(a3))));
                uint16x8_t p = vpaddq_u16(lo, hi);
                uint16x8_t q = vpaddq_u16(p, p);
                uint8x8_t res = vshrn_n_u16(q, 4);
                uint32_t val = vget_lane_u32(vreinterpret_u32_u8(res), 0);
                memcpy(oy + xx + half * 4, &val, 4);
            }
        }
        if ((yy & 1) == 0) {
            int cy = yy >> 1;
            const uint8_t *su = u + (size_t)sxc * us, *sv = v + (size_t)sxc * vs;
            for (int cx = 0; cx < DEPTH_W / 2; cx++) {
                int cxs = cx * 4 + 1; if (cxs > w / 2 - 2) cxs = w / 2 - 2;
                du[cy * (DEPTH_W / 2) + cx] = (uint8_t)((su[cxs] + su[cxs + 1]) >> 1);
                dv[cy * (DEPTH_W / 2) + cx] = (uint8_t)((sv[cxs] + sv[cxs + 1]) >> 1);
            }
        }
    }
}
/* ---- depth map preprocessing ----------------------------------------- */
static void smooth3x3(const uint8_t *src, uint8_t *dst)
{
    for (int y = 0; y < DEPTH_H; y++) {
        const uint8_t *r0 = src + (y > 0 ? y - 1 : 0) * DEPTH_W;
        const uint8_t *r1 = src + y * DEPTH_W;
        const uint8_t *r2 = src + (y < DEPTH_H - 1 ? y + 1 : DEPTH_H - 1) * DEPTH_W;
        uint8_t *o = dst + y * DEPTH_W;
        for (int x = 0; x < DEPTH_W; x++) {
            int x0 = x > 0 ? x - 1 : 0, x1 = x < DEPTH_W - 1 ? x + 1 : DEPTH_W - 1;
            int s = r0[x0] + r0[x] + r0[x1] + r1[x0] + r1[x] + r1[x1] + r2[x0] + r2[x] + r2[x1];
            o[x] = (uint8_t)((s + 4) / 9);
        }
    }
}

static void normalize_depth(struct depth3d *c, int invert)
{
    if (c->model == 0) {
        const int8_t *q = (const int8_t *)c->out_ptr;
        for (int i = 0; i < DEPTH_W * DEPTH_H; i++) {
            int v = (int)q[i] + 128;
            if (v < 0) v = 0;
            if (v > 255) v = 255;
            c->dmap[i] = (uint8_t)(invert ? 255 - v : v);
        }
    } else {
        const float *f = (const float *)c->out_ptr;
        float lo = 1e30f, hi = -1e30f;
        for (int i = 0; i < DEPTH_W * DEPTH_H; i++) {
            float v = f[i];
            if (v != v) continue;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        float range = hi - lo;
        if (!(range > 1e-12f)) range = 1.0f;
        for (int i = 0; i < DEPTH_W * DEPTH_H; i++) {
            float v = (f[i] - lo) / range;
            if (v < 0) v = 0;
            if (v > 1) v = 1;
            int q = (int)(v * 255.0f + 0.5f);
            c->dmap[i] = (uint8_t)(invert ? 255 - q : q);
        }
    }
    smooth3x3(c->dmap, c->dmap2);
    memcpy(c->dmap, c->dmap2, sizeof(c->dmap));
}

int depth3d_prepare(struct depth3d *c, const uint8_t *y, const uint8_t *u, const uint8_t *v,
                    int ys, int us, int vs, int w, int h)
{
    if (!c || !y || !u || !v || w != 1920 || h != 1080 ||
        ys < w || us < w/2 || vs < w/2) return -1;
    downscale(c, y, u, v, ys, us, vs, w, h);
    const size_t n = sizeof c->prev_in;
    c->same_input = c->have_prev && memcmp(c->prev_in, c->in_ptr, n) == 0;
    if (!c->same_input) memcpy(c->prev_in, c->in_ptr, n);
    c->have_prev = 1;
    return 0;
}

int64_t depth3d_forward_us(const struct depth3d *c) { return c->forward_us; }
int depth3d_reused(const struct depth3d *c) { return c->reused; }

int depth3d_infer(struct depth3d *c, int level, int invert, float *tiles, int rows, int cols)
{
    if (!c || !tiles || rows <= 0 || cols <= 0) return -1;
    if (level < 1) level = 1;
    if (level > 4) level = 4;
    if (c->same_input && c->have_out) {
        /* Same input as the last successful forward pass: its output is still in out_buf. */
        c->reused = 1;
        c->forward_us = 0;
        if (c->dmap_invert != invert) { normalize_depth(c, invert); c->dmap_invert = invert; }
    } else {
        c->reused = 0;
        c->have_out = 0;
        if (c->api.flush(&c->in_buf)) return -2;
        struct timespec begin, end;
        clock_gettime(CLOCK_MONOTONIC, &begin);
        int rc = c->api.forward(c->handle, NULL, &c->in_buf, &c->out_buf, 1, 0);
        clock_gettime(CLOCK_MONOTONIC, &end);
        c->forward_us = (end.tv_sec-begin.tv_sec)*1000000LL + (end.tv_nsec-begin.tv_nsec)/1000;
        if (c->api.invalidate(&c->out_buf)) return -2;
        if (rc) return -2;
        c->have_out = 1;
        normalize_depth(c, invert);
        c->dmap_invert = invert;
    }

    static const float k_shift[5] = {0.0f, 6.0f, 12.0f, 20.0f, 30.0f};
    float maxsh = k_shift[level];
    const uint8_t *dm = c->dmap;
    for (int r = 0; r < rows; r++) {
        float fy = ((float)r + 0.5f) * (float)DEPTH_H / (float)rows - 0.5f;
        int y0 = (int)fy; if (y0 < 0) y0 = 0; if (y0 > DEPTH_H - 2) y0 = DEPTH_H - 2;
        float wy = fy - (float)y0;
        for (int col = 0; col < cols; col++) {
            float fx = ((float)col + 0.5f) * (float)DEPTH_W / (float)cols - 0.5f;
            int x0 = (int)fx; if (x0 < 0) x0 = 0; if (x0 > DEPTH_W - 2) x0 = DEPTH_W - 2;
            float wx = fx - (float)x0;
            /* Subpixel bilinear sampling keeps the model's silhouette at tile
             * boundaries. A 5x5 box here smeared depth across ~20x20 source
             * pixels, most visibly along subtitles and the lower image edge. */
            const uint8_t *p = dm + y0 * DEPTH_W + x0;
            float top = p[0] + wx * ((float)p[1] - p[0]);
            float bot = p[DEPTH_W] + wx * ((float)p[DEPTH_W + 1] - p[DEPTH_W]);
            float val = top + wy * (bot - top);
            float vv = val - 38.0f;
            if (vv < 0.0f) vv = 0.0f;
            if (vv > 217.0f) vv = 217.0f;
            tiles[r * cols + col] = vv * maxsh / 217.0f;
        }
    }
    return 0;
}

/* ---- warp ------------------------------------------------------------- */
struct warp_job {
    const uint8_t *y, *u, *v;
    int ys, us, vs, w, h;
    const uint8_t *dmap;
    uint16_t shift_lut[256];
    uint8_t *out_l, *out_r;
    int y_begin, y_end;
};

static void warp_rows(struct warp_job *j)
{
    int w = j->w, h = j->h, ys = j->ys, us = j->us, vs = j->vs;
    int cw = w / 2, ch = h / 2;
    size_t ysz = (size_t)w * h, csz = (size_t)cw * ch;
    uint8_t *ly = j->out_l, *lu = ly + ysz, *lv = lu + csz;
    uint8_t *ry = j->out_r, *ru = ry + ysz, *rv = ru + csz;
    uint16_t shift_row[DEPTH_W];
    int max8 = (w - 1) << 8;
    for (int y = j->y_begin; y < j->y_end; y++) {
        int dy16 = (int)(((int64_t)y * DEPTH_H << 16) / h);
        int dr0 = dy16 >> 16, dr1 = dr0 + 1;
        int wy = (dy16 >> 8) & 255;
        if (dr0 >= DEPTH_H) dr0 = DEPTH_H - 1;
        if (dr1 >= DEPTH_H) dr1 = DEPTH_H - 1;
        const uint8_t *d0 = j->dmap + dr0 * DEPTH_W, *d1 = j->dmap + dr1 * DEPTH_W;
        for (int c = 0; c < DEPTH_W; c++) {
            int val = (d0[c] * (256 - wy) + d1[c] * wy) >> 8;
            if (val < 0) val = 0;
            if (val > 255) val = 255;
            shift_row[c] = j->shift_lut[val];
        }
        const uint8_t *sy = j->y + (size_t)y * ys;
        uint8_t *oyl = ly + (size_t)y * w, *oyr = ry + (size_t)y * w;
        for (int c = 0; c < DEPTH_W; c += 4) {
            uint32_t L[4], R[4];
            for (int b = 0; b < 4; b++) {
                int c2 = c + b;
                int sh = shift_row[c2];
                int x0 = c2 << 2;
                int baseL = (x0 << 8) - sh, baseR = (x0 << 8) + sh;
                int iL = baseL >> 8, iR = baseR >> 8;
                if (iL >= 0 && iL <= w - 8 && iR >= 0 && iR <= w - 8) {
                    int fL = baseL & 255, fR = baseR & 255;
                    uint8x8_t lv8 = vld1_u8(sy + iL);
                    uint16x8_t lw = vmovl_u8(lv8);
                    uint16x4_t la = vget_low_u16(lw);
                    uint16x4_t lb = vget_low_u16(vextq_u16(lw, lw, 1));
                    uint16x4_t lr = vadd_u16(vmul_n_u16(la, (uint16_t)(256 - fL)), vmul_n_u16(lb, (uint16_t)fL));
                    uint16x4_t lr2 = vrshr_n_u16(lr, 8);
                    L[b] = vget_lane_u32(vreinterpret_u32_u8(vmovn_u16(vcombine_u16(lr2, lr2))), 0);

                    uint8x8_t rv8 = vld1_u8(sy + iR);
                    uint16x8_t rw = vmovl_u8(rv8);
                    uint16x4_t ra = vget_low_u16(rw);
                    uint16x4_t rb = vget_low_u16(vextq_u16(rw, rw, 1));
                    uint16x4_t rr = vadd_u16(vmul_n_u16(ra, (uint16_t)(256 - fR)), vmul_n_u16(rb, (uint16_t)fR));
                    uint16x4_t rr2 = vrshr_n_u16(rr, 8);
                    R[b] = vget_lane_u32(vreinterpret_u32_u8(vmovn_u16(vcombine_u16(rr2, rr2))), 0);
                } else {
                    uint8_t tl[4], tr[4];
                    for (int k = 0; k < 4; k++) {
                        int px = x0 + k;
                        int sxl = (px << 8) - sh, sxr = (px << 8) + sh;
                        if (sxl < 0) sxl = 0; else if (sxl > max8) sxl = max8;
                        if (sxr < 0) sxr = 0; else if (sxr > max8) sxr = max8;
                        int xl0 = sxl >> 8, xr0 = sxr >> 8;
                        int fl = sxl & 255, fr = sxr & 255;
                        int xl1 = xl0 < w - 1 ? xl0 + 1 : w - 1;
                        int xr1 = xr0 < w - 1 ? xr0 + 1 : w - 1;
                        tl[k] = (uint8_t)((sy[xl0] * (256 - fl) + sy[xl1] * fl) >> 8);
                        tr[k] = (uint8_t)((sy[xr0] * (256 - fr) + sy[xr1] * fr) >> 8);
                    }
                    memcpy(&L[b], tl, 4); memcpy(&R[b], tr, 4);
                }
            }
            int x0 = c << 2;
            uint64_t lv0 = (uint64_t)L[1] << 32 | L[0];
            uint64_t lv1 = (uint64_t)L[3] << 32 | L[2];
            uint64_t rv0 = (uint64_t)R[1] << 32 | R[0];
            uint64_t rv1 = (uint64_t)R[3] << 32 | R[2];
            memcpy(oyl + x0, &lv0, 8); memcpy(oyl + x0 + 8, &lv1, 8);
            memcpy(oyr + x0, &rv0, 8); memcpy(oyr + x0 + 8, &rv1, 8);
        }
        if ((y & 1) == 0) {
            int cy = y >> 1;
            const uint8_t *suc = j->u + (size_t)cy * us, *svc = j->v + (size_t)cy * vs;
            uint8_t *oul = lu + (size_t)cy * cw, *ouv = lv + (size_t)cy * cw;
            uint8_t *our = ru + (size_t)cy * cw, *ovr = rv + (size_t)cy * cw;
            uint8_t bu[16], bul[16], bur[16], bvl[16], bvr[16];
            (void)bu;
            for (int c = 0; c < DEPTH_W; c += 8) {
                for (int b = 0; b < 8; b++) {
                    int c2 = c + b;
                    int sh = shift_row[c2] >> 1;
                    int cx0 = c2 << 1;
                    int baseL = (cx0 << 8) - sh, baseR = (cx0 << 8) + sh;
                    for (int k = 0; k < 2; k++) {
                        int il = (baseL + (k << 8) + 128) >> 8;
                        int ir = (baseR + (k << 8) + 128) >> 8;
                        if (il < 0) il = 0; else if (il >= cw) il = cw - 1;
                        if (ir < 0) ir = 0; else if (ir >= cw) ir = cw - 1;
                        int idx = b * 2 + k;
                        bul[idx] = suc[il]; bur[idx] = suc[ir];
                        bvl[idx] = svc[il]; bvr[idx] = svc[ir];
                    }
                }
                int cx = c << 1;
                vst1q_u8(oul + cx, vld1q_u8(bul));
                vst1q_u8(our + cx, vld1q_u8(bur));
                vst1q_u8(ouv + cx, vld1q_u8(bvl));
                vst1q_u8(ovr + cx, vld1q_u8(bvr));
            }
        }
    }
}

static void *warp_worker(void *arg)
{
    struct warp_job *j = arg;
    warp_rows(j);
    free(j);
    return NULL;
}

int depth3d_process(struct depth3d *c, int level, int invert,
                    const uint8_t *y, const uint8_t *u, const uint8_t *v,
                    int ys, int us, int vs, int w, int h,
                    uint8_t *out_l, uint8_t *out_r)
{
    if (!c || !y || !u || !v || !out_l || !out_r) return -1;
    if (w != 1920 || h != 1080) return -1;
    if (level < 1) level = 1;
    if (level > 4) level = 4;
    c->have_out = 0;   /* this path overwrites the NPU input and output without the cache */
    struct timespec t0, t1, t2, t3;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    downscale(c, y, u, v, ys, us, vs, w, h);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (c->api.flush(&c->in_buf)) return -2;
    int rc = c->api.forward(c->handle, NULL, &c->in_buf, &c->out_buf, 1, 0);
    if (c->api.invalidate(&c->out_buf)) return -2;
    if (rc) return -2;
    clock_gettime(CLOCK_MONOTONIC, &t2);
    normalize_depth(c, invert);
    clock_gettime(CLOCK_MONOTONIC, &t3);

    static const float k_shift[5] = {0.0f, 6.0f, 12.0f, 20.0f, 30.0f};
    float maxsh = k_shift[level] * (float)w / 1920.0f;
    struct warp_job job;
    memset(&job, 0, sizeof job);
    for (int i = 0; i < 256; i++) {
        int vv = i - 38;
        if (vv < 0) vv = 0;
        if (vv > 217) vv = 217;
        job.shift_lut[i] = (uint16_t)((int)(vv * maxsh * 256.0f / 217.0f + 0.5f));
    }
    job.y = y; job.u = u; job.v = v;
    job.ys = ys; job.us = us; job.vs = vs; job.w = w; job.h = h;
    job.dmap = c->dmap; job.out_l = out_l; job.out_r = out_r;
    enum { NT = 4 };
    pthread_t th[NT - 1];
    int bounds[NT + 1];
    for (int i = 0; i <= NT; i++) bounds[i] = h * i / NT;
    int started = 0;
    for (int i = 0; i < NT - 1; i++) {
        struct warp_job *jw = malloc(sizeof *jw);
        if (!jw) break;
        *jw = job;
        jw->y_begin = bounds[i];
        jw->y_end = bounds[i + 1];
        if (pthread_create(&th[i], NULL, warp_worker, jw) != 0) { free(jw); break; }
        started++;
    }
    if (started < NT - 1) {
        /* Never return while workers still write into out_l/out_r. */
        for (int i = 0; i < started; i++) pthread_join(th[i], NULL);
        return -3;
    }
    job.y_begin = bounds[NT - 1];
    job.y_end = bounds[NT];
    warp_rows(&job);
    for (int i = 0; i < NT - 1; i++) pthread_join(th[i], NULL);
    struct timespec t4;
    clock_gettime(CLOCK_MONOTONIC, &t4);
    double ms = 1e3;
    printf("depth3d: down %.1f fwd %.1f norm %.1f warp %.1f ms\n",
           ((t1.tv_sec-t0.tv_sec)*1e9+(t1.tv_nsec-t0.tv_nsec))/1e6,
           ((t2.tv_sec-t1.tv_sec)*1e9+(t2.tv_nsec-t1.tv_nsec))/1e6,
           ((t3.tv_sec-t2.tv_sec)*1e9+(t3.tv_nsec-t2.tv_nsec))/1e6,
           ((t4.tv_sec-t3.tv_sec)*1e9+(t4.tv_nsec-t3.tv_nsec))/1e6);
    (void)ms;
    return 0;
}
