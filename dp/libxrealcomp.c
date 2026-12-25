/* libxrealcomp.so - LD_PRELOAD compositor shim for Pilot-free DP host (dpgdc).
 *
 * Intercepts dlsym() calls for the OSD display path (libdisplayservice.so) used by
 * all XREAL apps (xreal_filemanager, xreal_plex, xreal_miniplay, etc.):
 *   - AR_MPI_VB_CreatePool / DestroyPool: returns a virtual pool (0 MB MMZ for OSD)
 *   - get_osd_vb_frame / put_osd_vb_frame: allocates normal cached RAM (malloc)
 *   - enable_osd_vo_layer / AR_MPI_VO_* on layers 1 & 17: no-op (OSD never covers GDC)
 *   - send_frame_to_osd(eye, frame): on eye 0, NEON-converts RGB565 / BGRA8888 to
 *     YUV420P (BT.601 full range) into 3 MMZ buffers (9 MB for 1080p, 4 MB for 720p)
 *     and publishes the physical addresses to /dev/shm/xreal_frame for dpgdc.
 *
 * Result: every app gets hardware 120 Hz 3DoF head-follow and screen distance via GDC
 * with zero per-app code changes and less MMZ usage than stock OSD.
 */
#define _GNU_SOURCE
#include <arm_acle.h>
#include <arm_neon.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include <unistd.h>

#include "../src/xreal_frame.h"

#define FAKE_POOL_ID 99
#define OSD_FORMAT_RGB565 2
#define OSD_FORMAT_ARGB 11
#define OSD_FORMAT_YUV420P 23
#define MAX_COMP_BUFS 3

struct display_frame {
    uint32_t width, height, format, stride, size, block, pool;
    uint8_t driver_data0[0x5c - 0x1c];
    uint32_t plane_stride;
    uint8_t driver_data0b[0xf0 - 0x60];
    uint64_t phys_addr;
    uint8_t driver_data1[0x120 - 0xf8];
    uint32_t *pixels;
    uint8_t tail[0x2a8 - 0x128];
};

struct display_pool_config {
    uint64_t block_size;
    uint32_t block_count, remap_mode;
    char memory_zone[24];
};

typedef void *(*dlsym_fn)(void *, const char *);
static dlsym_fn g_real_dlsym = NULL;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* Real VO / VB pointers for passthrough on non-OSD layers/pools */
static int (*g_real_vb_destroy)(int) = NULL;
static int (*g_real_vo_set_layer_attr)(int, const void *) = NULL;
static int (*g_real_vo_set_layer_pos)(int, const void *) = NULL;
static int (*g_real_vo_set_buf_len)(int, uint32_t) = NULL;
static int (*g_real_vo_enable_layer)(int) = NULL;
static int (*g_real_vo_set_chn_attr)(int, int, const void *) = NULL;
static int (*g_real_vo_enable_chn)(int, int) = NULL;
static int (*g_real_vo_disable_chn)(int, int) = NULL;
static int (*g_real_vo_disable_layer)(int) = NULL;

/* MMZ + compositor state */
static int (*g_mmz_alloc)(uint64_t *, void **, const char *, const char *, uint32_t) = NULL;
static __typeof__(g_mmz_alloc) g_mmz_uncached;
static int g_uncached[MAX_COMP_BUFS];
static int (*g_mmz_free)(uint64_t, void *) = NULL;
static int (*g_mmz_flush)(uint64_t, void *, uint32_t) = NULL;
static int (*g_sys_init)(void) = NULL;

static uint64_t g_pa[MAX_COMP_BUFS];
static void *g_va[MAX_COMP_BUFS];
static int g_nbufs = 0;
static int g_next = 0;
static int g_prepared = -1, g_last = -1;
static uint32_t g_w = 0, g_h = 0, g_bytes = 0;
static struct xreal_frame_shm *g_shm = NULL;
static int g_enabled = -1;

/* Checksum of the source row that each row of a buffer was converted from; 0 = unknown.
 * A menu usually changes a few rows, so the others need no conversion. */
#define COMP_MAX_ROWS 1088
static uint64_t g_row_sum[MAX_COMP_BUFS][COMP_MAX_ROWS];

static void comp_forget_rows(int idx) { memset(g_row_sum[idx], 0, sizeof(g_row_sum[idx])); }

static void init_real_dlsym(void) {
    if (__atomic_load_n(&g_real_dlsym, __ATOMIC_ACQUIRE)) return;
    dlsym_fn fn = (dlsym_fn)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17");
    if (!fn) fn = (dlsym_fn)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
    __atomic_store_n(&g_real_dlsym, fn, __ATOMIC_RELEASE);
}

static int comp_is_enabled(void) {
    if (g_enabled >= 0) return g_enabled;
    const char *no = getenv("XREAL_NO_COMP");
    if ((no && no[0] == '1') || access("/usrdata/opt/var/no_compositor", F_OK) == 0) {
        g_enabled = 0;
    } else {
        g_enabled = 1;
    }
    return g_enabled;
}

static void comp_publish(int idx, int active) {
    if (!g_shm) return;
    uint32_t ysz = g_w * g_h;
    g_prepared = -1;
    g_last = idx;
    g_shm->seq++;
    __sync_synchronize();
    g_shm->magic = XREAL_FRAME_MAGIC;
    g_shm->pid = (int32_t)getpid();
    g_shm->w = g_w;
    g_shm->h = g_h;
    g_shm->stride_y = g_w;
    g_shm->stride_c = g_w / 2;
    if (idx >= 0) {
        g_shm->pa_y = (uint32_t)g_pa[idx];
        g_shm->pa_u = (uint32_t)(g_pa[idx] + ysz);
        g_shm->pa_v = (uint32_t)(g_pa[idx] + ysz + ysz / 4);
        g_shm->fmt = 2;
        g_shm->frame++;
    }
    g_shm->active = (uint32_t)active;
    __sync_synchronize();
    g_shm->seq++;
    /* Wake the shared compositor as soon as the complete frame is visible. */
    syscall(SYS_futex, &g_shm->seq, FUTEX_WAKE, 1, NULL, NULL, 0);
}

/* Public capability check: the player may use the YUV API only when our
 * compositor intercepts it, without reinitializing the firmware VO client. */
int xreal_comp_active(void) { return comp_is_enabled(); }

static void comp_release_locked(void) {
    if (g_shm) {
        if (g_shm->pid == (int32_t)getpid()) {
            comp_publish(-1, 0);
            usleep(60000); /* let dpgdc switch to dummy before freeing MMZ */
        }
        munmap(g_shm, 4096);
        g_shm = NULL;
    }
    if (g_mmz_free) {
        for (int i = 0; i < g_nbufs; i++) {
            if (g_va[i]) {
                g_mmz_free(g_pa[i], g_va[i]);
                g_va[i] = NULL;
                g_pa[i] = 0;
            }
        }
    }
    memset(g_row_sum, 0, sizeof(g_row_sum));
    g_prepared = g_last = -1;
    g_nbufs = 0;
    g_next = 0;
    g_w = 0;
    g_h = 0;
    g_bytes = 0;
}

__attribute__((destructor))
static void comp_fini(void) {
    pthread_mutex_lock(&g_lock);
    comp_release_locked();
    pthread_mutex_unlock(&g_lock);
}

/* Workers finish their bands before returning. Order all writes before
 * publishing a physical address to the display engine, including overlays. */
static void comp_finish_write(int idx) {
    if (g_uncached[idx]) __sync_synchronize();
    else g_mmz_flush(g_pa[idx], g_va[idx], g_bytes);
}

static int comp_ensure_buffers_locked(uint32_t w, uint32_t h, int stream) {
    w &= ~1u;
    h &= ~1u;
    if (w == 0 || h == 0) return -1;
    if (g_nbufs > 0 && g_w == w && g_h == h && g_shm) return 0;

    comp_release_locked();

    if (!g_mmz_alloc) {
        init_real_dlsym();
        void *ms = dlopen("/usr/lib/libmpi_sys.so", RTLD_NOW | RTLD_GLOBAL);
        void *ds = dlopen("/lib/libdisplayservice.so", RTLD_NOW | RTLD_GLOBAL);
        if (ds && g_real_dlsym) g_sys_init = g_real_dlsym(ds, "AR_MPI_SYS_Init");
        if (ms && g_real_dlsym) {
            g_mmz_alloc = g_real_dlsym(ms, "AR_MPI_SYS_MmzAlloc_Cached");
            g_mmz_uncached = g_real_dlsym(ms, "AR_MPI_SYS_MmzAlloc");
            g_mmz_free = g_real_dlsym(ms, "AR_MPI_SYS_MmzFree");
            g_mmz_flush = g_real_dlsym(ms, "AR_MPI_SYS_MmzFlushCache");
        }
        if (g_sys_init) (void)g_sys_init();
    }
    if (!g_mmz_alloc || !g_mmz_free || !g_mmz_flush) {
        fprintf(stderr, "libxrealcomp: MMZ API unavailable\n");
        return -1;
    }

    uint32_t ysz = w * h;
    uint32_t bytes = ysz * 3 / 2;
    g_w = w;
    g_h = h;
    g_bytes = bytes;

    for (int i = 0; i < MAX_COMP_BUFS; i++) {
        g_uncached[i] = stream && g_mmz_uncached && !getenv("XREAL_COMP_FORCE_CACHED") &&
            g_mmz_uncached(&g_pa[i], &g_va[i], "CompYUV", NULL, bytes) == 0 && g_va[i];
        if (!g_uncached[i] &&
            (g_mmz_alloc(&g_pa[i], &g_va[i], "CompYUV", NULL, bytes) != 0 || !g_va[i])) {
            if (g_nbufs >= 2) break; /* 2 buffers still work under tight MMZ */
            fprintf(stderr, "libxrealcomp: MMZ alloc failed (%u KB x %d)\n", bytes / 1024, i + 1);
            comp_release_locked();
            return -1;
        }
        g_nbufs++;
        memset(g_va[i], 0x00, ysz);
        memset((uint8_t *)g_va[i] + ysz, 0x80, ysz / 2);
        comp_finish_write(i);
    }

    int fd = open(XREAL_FRAME_SHM, O_RDWR | O_CREAT, 0644);
    if (fd < 0 || ftruncate(fd, 4096) != 0) {
        if (fd >= 0) close(fd);
        comp_release_locked();
        return -1;
    }
    void *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) {
        comp_release_locked();
        return -1;
    }
    g_shm = (struct xreal_frame_shm *)m;
    fprintf(stderr, "libxrealcomp: ready %ux%u (%d x %u KB MMZ)\n", w, h, g_nbufs, bytes / 1024);
    return 0;
}

/* NEON RGB565 -> YUV420P (BT.601 full range, matching launcher osd.c).
 * Processes 8 pixels per step; chroma taken from even x on even y. */
static void convert_rgb565_yuv420p(const uint16_t *src, uint32_t w, uint32_t y0, uint32_t y1,
                                   uint32_t src_stride_px, uint8_t *yp, uint8_t *up, uint8_t *vp) {
    const uint8x8_t c77 = vdup_n_u8(77);
    const uint8x8_t c150 = vdup_n_u8(150);
    const uint8x8_t c29 = vdup_n_u8(29);
    const uint16x8_t c128u = vdupq_n_u16(128);
    const int16x8_t c_u_r = vdupq_n_s16(-43);
    const int16x8_t c_u_g = vdupq_n_s16(-85);
    const int16x8_t c_u_b = vdupq_n_s16(128);
    const int16x8_t c_v_r = vdupq_n_s16(128);
    const int16x8_t c_v_g = vdupq_n_s16(-107);
    const int16x8_t c_v_b = vdupq_n_s16(-21);
    const int16x8_t c128s = vdupq_n_s16(128);
    const uint16x8_t mask31 = vdupq_n_u16(31);
    const uint16x8_t mask63 = vdupq_n_u16(63);

    for (uint32_t y = y0; y < y1; y++) {
        const uint16_t *row = src + (size_t)y * src_stride_px;
        uint8_t *yo = yp + (size_t)y * w;
        int chroma = !(y & 1);
        uint8_t *uo = up + (size_t)(y >> 1) * (w >> 1);
        uint8_t *vo = vp + (size_t)(y >> 1) * (w >> 1);

        uint32_t x = 0;
        for (; x + 16 <= w; x += 16) {
            uint16x8_t p0 = vld1q_u16(row + x);
            uint16x8_t p1 = vld1q_u16(row + x + 8);

            /* Expand RGB565 -> 8-bit R, G, B */
            uint16x8_t r0_5 = vshrq_n_u16(p0, 11);
            uint16x8_t g0_6 = vandq_u16(vshrq_n_u16(p0, 5), mask63);
            uint16x8_t b0_5 = vandq_u16(p0, mask31);
            uint8x8_t r0 = vmovn_u16(vorrq_u16(vshlq_n_u16(r0_5, 3), vshrq_n_u16(r0_5, 2)));
            uint8x8_t g0 = vmovn_u16(vorrq_u16(vshlq_n_u16(g0_6, 2), vshrq_n_u16(g0_6, 4)));
            uint8x8_t b0 = vmovn_u16(vorrq_u16(vshlq_n_u16(b0_5, 3), vshrq_n_u16(b0_5, 2)));

            uint16x8_t r1_5 = vshrq_n_u16(p1, 11);
            uint16x8_t g1_6 = vandq_u16(vshrq_n_u16(p1, 5), mask63);
            uint16x8_t b1_5 = vandq_u16(p1, mask31);
            uint8x8_t r1 = vmovn_u16(vorrq_u16(vshlq_n_u16(r1_5, 3), vshrq_n_u16(r1_5, 2)));
            uint8x8_t g1 = vmovn_u16(vorrq_u16(vshlq_n_u16(g1_6, 2), vshrq_n_u16(g1_6, 4)));
            uint8x8_t b1 = vmovn_u16(vorrq_u16(vshlq_n_u16(b1_5, 3), vshrq_n_u16(b1_5, 2)));

            /* Y = (77*R + 150*G + 29*B + 128) >> 8 */
            uint16x8_t acc0 = vmlal_u8(vmlal_u8(vmlal_u8(c128u, r0, c77), g0, c150), b0, c29);
            uint16x8_t acc1 = vmlal_u8(vmlal_u8(vmlal_u8(c128u, r1, c77), g1, c150), b1, c29);
            vst1_u8(yo + x, vshrn_n_u16(acc0, 8));
            vst1_u8(yo + x + 8, vshrn_n_u16(acc1, 8));

            if (chroma) {
                /* Take even pixels from the 16-pixel block -> 8 chroma samples */
                uint8x8_t re = vuzp1_u8(r0, r1);
                uint8x8_t ge = vuzp1_u8(g0, g1);
                uint8x8_t be = vuzp1_u8(b0, b1);
                int16x8_t rs = vreinterpretq_s16_u16(vmovl_u8(re));
                int16x8_t gs = vreinterpretq_s16_u16(vmovl_u8(ge));
                int16x8_t bs = vreinterpretq_s16_u16(vmovl_u8(be));

                int16x8_t u16 = vmlaq_s16(vmlaq_s16(vmlaq_s16(c128s, rs, c_u_r), gs, c_u_g), bs, c_u_b);
                int16x8_t v16 = vmlaq_s16(vmlaq_s16(vmlaq_s16(c128s, rs, c_v_r), gs, c_v_g), bs, c_v_b);
                u16 = vaddq_s16(vshrq_n_s16(u16, 8), c128s);
                v16 = vaddq_s16(vshrq_n_s16(v16, 8), c128s);
                vst1_u8(uo + (x >> 1), vqmovun_s16(u16));
                vst1_u8(vo + (x >> 1), vqmovun_s16(v16));
            }
        }
        for (; x < w; x++) {
            uint16_t p = row[x];
            int r = (((p >> 11) & 31) * 527 + 23) >> 6;
            int g = (((p >> 5) & 63) * 259 + 33) >> 6;
            int b = ((p & 31) * 527 + 23) >> 6;
            yo[x] = (uint8_t)((77 * r + 150 * g + 29 * b + 128) >> 8);
            if (chroma && !(x & 1)) {
                int cu = ((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128;
                int cv = ((128 * r - 107 * g - 21 * b + 128) >> 8) + 128;
                uo[x >> 1] = (uint8_t)(cu < 0 ? 0 : cu > 255 ? 255 : cu);
                vo[x >> 1] = (uint8_t)(cv < 0 ? 0 : cv > 255 ? 255 : cv);
            }
        }
    }
}

/* NEON BGRA8888 (0xAARRGGBB LE = B,G,R,A bytes) -> YUV420P (BT.601 full range). */
static void convert_bgra_yuv420p(const uint32_t *src, uint32_t w, uint32_t y0, uint32_t y1,
                                 uint32_t src_stride_px, uint8_t *yp, uint8_t *up, uint8_t *vp) {
    const uint8x8_t c77 = vdup_n_u8(77);
    const uint8x8_t c150 = vdup_n_u8(150);
    const uint8x8_t c29 = vdup_n_u8(29);
    const uint16x8_t c128u = vdupq_n_u16(128);
    const int16x8_t c_u_r = vdupq_n_s16(-43);
    const int16x8_t c_u_g = vdupq_n_s16(-85);
    const int16x8_t c_u_b = vdupq_n_s16(128);
    const int16x8_t c_v_r = vdupq_n_s16(128);
    const int16x8_t c_v_g = vdupq_n_s16(-107);
    const int16x8_t c_v_b = vdupq_n_s16(-21);
    const int16x8_t c128s = vdupq_n_s16(128);

    for (uint32_t y = y0; y < y1; y++) {
        const uint8_t *row = (const uint8_t *)(src + (size_t)y * src_stride_px);
        uint8_t *yo = yp + (size_t)y * w;
        int chroma = !(y & 1);
        uint8_t *uo = up + (size_t)(y >> 1) * (w >> 1);
        uint8_t *vo = vp + (size_t)(y >> 1) * (w >> 1);

        uint32_t x = 0;
        for (; x + 16 <= w; x += 16) {
            uint8x8x4_t p0 = vld4_u8(row + (size_t)x * 4);
            uint8x8x4_t p1 = vld4_u8(row + (size_t)(x + 8) * 4);
            /* val[0]=B, val[1]=G, val[2]=R, val[3]=A */
            uint16x8_t acc0 = vmlal_u8(vmlal_u8(vmlal_u8(c128u, p0.val[2], c77), p0.val[1], c150), p0.val[0], c29);
            uint16x8_t acc1 = vmlal_u8(vmlal_u8(vmlal_u8(c128u, p1.val[2], c77), p1.val[1], c150), p1.val[0], c29);
            vst1_u8(yo + x, vshrn_n_u16(acc0, 8));
            vst1_u8(yo + x + 8, vshrn_n_u16(acc1, 8));

            if (chroma) {
                uint8x8_t re = vuzp1_u8(p0.val[2], p1.val[2]);
                uint8x8_t ge = vuzp1_u8(p0.val[1], p1.val[1]);
                uint8x8_t be = vuzp1_u8(p0.val[0], p1.val[0]);
                int16x8_t rs = vreinterpretq_s16_u16(vmovl_u8(re));
                int16x8_t gs = vreinterpretq_s16_u16(vmovl_u8(ge));
                int16x8_t bs = vreinterpretq_s16_u16(vmovl_u8(be));

                int16x8_t u16 = vmlaq_s16(vmlaq_s16(vmlaq_s16(c128s, rs, c_u_r), gs, c_u_g), bs, c_u_b);
                int16x8_t v16 = vmlaq_s16(vmlaq_s16(vmlaq_s16(c128s, rs, c_v_r), gs, c_v_g), bs, c_v_b);
                u16 = vaddq_s16(vshrq_n_s16(u16, 8), c128s);
                v16 = vaddq_s16(vshrq_n_s16(v16, 8), c128s);
                vst1_u8(uo + (x >> 1), vqmovun_s16(u16));
                vst1_u8(vo + (x >> 1), vqmovun_s16(v16));
            }
        }
        for (; x < w; x++) {
            uint32_t px = ((const uint32_t *)row)[x];
            int r = (px >> 16) & 0xff, g = (px >> 8) & 0xff, b = px & 0xff;
            yo[x] = (uint8_t)((77 * r + 150 * g + 29 * b + 128) >> 8);
            if (chroma && !(x & 1)) {
                int cu = ((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128;
                int cv = ((128 * r - 107 * g - 21 * b + 128) >> 8) + 128;
                uo[x >> 1] = (uint8_t)(cu < 0 ? 0 : cu > 255 ? 255 : cu);
                vo[x >> 1] = (uint8_t)(cv < 0 ? 0 : cv > 255 ? 255 : cv);
            }
        }
    }
}

/* Four CRC32C lanes (the core has a latency of two per step), 64 bits together. Never 0. */
static uint64_t row_checksum(const void *row, size_t bytes, uint32_t seed) {
    const uint64_t *p = row;   /* rows are at least 4-byte aligned, the core allows the rest */
    uint32_t a = seed, b = ~seed, c = seed << 8, d = ~seed << 8;
    size_t words = bytes / 8, i = 0;
    for (; i + 8 <= words; i += 8) {
        __builtin_prefetch(p + i + 48);
        a = __crc32cd(a, p[i]);     b = __crc32cd(b, p[i + 1]);
        c = __crc32cd(c, p[i + 2]); d = __crc32cd(d, p[i + 3]);
        a = __crc32cd(a, p[i + 4]); b = __crc32cd(b, p[i + 5]);
        c = __crc32cd(c, p[i + 6]); d = __crc32cd(d, p[i + 7]);
    }
    for (; i < words; i++) a = __crc32cd(a, p[i]);
    for (i *= 8; i < bytes; i++) a = __crc32cb(a, ((const uint8_t *)row)[i]);
    uint64_t sum = (uint64_t)__crc32cw(a, c) << 32 | __crc32cw(b, d);
    return sum ? sum : 1;
}

/* Converts the rows of a frame that differ from what the buffer already holds. Each output
 * row (and the chroma row of an even one) depends on its own source row only. */
static void convert_changed_rows(const void *pixels, uint32_t format, uint32_t w, uint32_t h,
                                 uint32_t stride_px, uint8_t *yp, uint8_t *up, uint8_t *vp,
                                 uint64_t *sums) {
    uint32_t bpp = format == OSD_FORMAT_RGB565 ? 2 : 4;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = (const uint8_t *)pixels + (size_t)y * stride_px * bpp;
        if (y < COMP_MAX_ROWS) {
            uint64_t sum = row_checksum(row, (size_t)w * bpp, bpp);
            if (sums[y] == sum) continue;
            sums[y] = sum;
        }
        if (bpp == 2) convert_rgb565_yuv420p(pixels, w, y, y + 1, stride_px, yp, up, vp);
        else convert_bgra_yuv420p(pixels, w, y, y + 1, stride_px, yp, up, vp);
    }
}

/* --- Hooked OSD / VB / VO functions --- */

static int comp_vb_create_pool(struct display_pool_config *cfg) {
    (void)cfg;
    return FAKE_POOL_ID;
}

static int comp_vb_destroy_pool(int pool) {
    if (pool == FAKE_POOL_ID) {
        pthread_mutex_lock(&g_lock);
        comp_release_locked();
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    return g_real_vb_destroy ? g_real_vb_destroy(pool) : 0;
}

static int comp_get_osd_vb_frame(struct display_frame *frame) {
    if (!frame) return -1;
    uint32_t w = frame->width ? frame->width : 1920;
    uint32_t h = frame->height ? frame->height : 1080;
    uint32_t bpp = (frame->format == OSD_FORMAT_RGB565) ? 2u : 4u;
    uint32_t sz = frame->size ? frame->size : (w * h * bpp);
    void *ptr = NULL;
    if (posix_memalign(&ptr, 64, sz) != 0 || !ptr) return -1;
    memset(ptr, 0, sz);
    frame->pixels = (uint32_t *)ptr;
    frame->phys_addr = 0; /* outside 0x33000000..0x40000000 so app skips ar_hal_sys_mmap_cache */
    frame->plane_stride = w * bpp;
    frame->size = sz;
    return 0;
}

static int comp_put_osd_vb_frame(struct display_frame *frame) {
    if (frame && frame->pixels) {
        free(frame->pixels);
        frame->pixels = NULL;
    }
    return 0;
}

static int comp_enable_osd_vo_layer(int eye, int x, int y, int w, int h, int fmt) {
    (void)eye; (void)x; (void)y; (void)w; (void)h; (void)fmt;
    return 0;
}

static int is_osd_layer(int layer) {
    return layer == 1 || layer == 17;
}

static int comp_vo_set_layer_attr(int layer, const void *attr) {
    if (is_osd_layer(layer)) return 0;
    return g_real_vo_set_layer_attr ? g_real_vo_set_layer_attr(layer, attr) : 0;
}

static int comp_vo_set_layer_pos(int layer, const void *pos) {
    if (is_osd_layer(layer)) return 0;
    return g_real_vo_set_layer_pos ? g_real_vo_set_layer_pos(layer, pos) : 0;
}

static int comp_vo_set_buf_len(int layer, uint32_t len) {
    if (is_osd_layer(layer)) return 0;
    return g_real_vo_set_buf_len ? g_real_vo_set_buf_len(layer, len) : 0;
}

static int comp_vo_enable_layer(int layer) {
    if (is_osd_layer(layer)) return 0;
    return g_real_vo_enable_layer ? g_real_vo_enable_layer(layer) : 0;
}

static int comp_vo_set_chn_attr(int layer, int chn, const void *attr) {
    if (is_osd_layer(layer)) return 0;
    return g_real_vo_set_chn_attr ? g_real_vo_set_chn_attr(layer, chn, attr) : 0;
}

static int comp_vo_enable_chn(int layer, int chn) {
    if (is_osd_layer(layer)) return 0;
    return g_real_vo_enable_chn ? g_real_vo_enable_chn(layer, chn) : 0;
}

static int comp_vo_disable_chn(int layer, int chn) {
    if (is_osd_layer(layer)) return 0;
    return g_real_vo_disable_chn ? g_real_vo_disable_chn(layer, chn) : 0;
}

static int comp_vo_disable_layer(int layer) {
    if (is_osd_layer(layer)) {
        if (layer == 1) {
            pthread_mutex_lock(&g_lock);
            comp_release_locked();
            pthread_mutex_unlock(&g_lock);
        }
        return 0;
    }
    return g_real_vo_disable_layer ? g_real_vo_disable_layer(layer) : 0;
}

static int comp_send_frame_to_osd(int eye, struct display_frame *frame) {
    if (eye != 0) return 0; /* dpgdc feeds both eyes from one source frame */
    if (!frame || !frame->pixels || !frame->width || !frame->height) return -1;

    pthread_mutex_lock(&g_lock);
    uint32_t w = frame->width & ~1u;
    uint32_t h = frame->height & ~1u;
    if (comp_ensure_buffers_locked(w, h, 0) != 0) {
        pthread_mutex_unlock(&g_lock);
        return -1;
    }

    int idx = g_next;
    g_next = (g_next + 1) % g_nbufs;
    uint8_t *yp = (uint8_t *)g_va[idx];
    uint32_t ysz = g_w * g_h;
    uint8_t *up = yp + ysz;
    uint8_t *vp = up + ysz / 4;

    uint32_t stride_px = frame->stride ? frame->stride : g_w;
    if (frame->format == OSD_FORMAT_YUV420P) {
        comp_forget_rows(idx);
        memcpy(yp, frame->pixels, g_bytes);
    } else {
        convert_changed_rows(frame->pixels, frame->format, g_w, g_h, stride_px, yp, up, vp,
                             g_row_sum[idx]);
    }
    comp_finish_write(idx);   /* a whole flush is 0.2 ms, not worth narrowing */
    comp_publish(idx, 1);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int comp_nr_display_config(const uint32_t *cfg) {
    if (!cfg) {
        pthread_mutex_lock(&g_lock);
        comp_release_locked();
        pthread_mutex_unlock(&g_lock);
    }
    return 0;
}

/* Render synchronously under the same ownership as NRDisplayDraw. */
int xreal_comp_render_i420(int (*render)(void *, uint8_t *), void *ctx) {
    if (!render) return -1;
    pthread_mutex_lock(&g_lock);
    if (comp_ensure_buffers_locked(1920, 1080, 1) != 0) {
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    int idx = g_next;
    g_next = (g_next + 1) % g_nbufs;
    comp_forget_rows(idx);
    if (render(ctx, g_va[idx])) {
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    comp_finish_write(idx);
    comp_publish(idx, 1);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* Movie frames are prepared ahead of their PTS. Only advance the ring
 * when publishing, so skipped frames cannot overwrite the visible slot.
 * One producer per process. No buffer escapes the synchronous callback. */
int xreal_comp_prepare_i420(int (*render)(void *, uint8_t *), void *ctx) {
    if (!render) return -1;
    pthread_mutex_lock(&g_lock);
    g_prepared = -1;
    int rc = comp_ensure_buffers_locked(1920, 1080, 1);
    if (!rc) {
        comp_forget_rows(g_next);
        rc = render(ctx, g_va[g_next]);
        if (!rc) {
            comp_finish_write(g_next);
            g_prepared = g_next;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/* A pause or progress overlay needs a private writable copy. Otherwise
 * publish the prepared buffer at the player clock deadline. */
int xreal_comp_finish_i420(uint8_t *overlay, uint32_t bytes) {
    int rc = -1;
    pthread_mutex_lock(&g_lock);
    if (g_shm && g_w == 1920 && g_h == 1080) {
        int idx = g_prepared >= 0 ? g_prepared : g_last;
        if (overlay && bytes >= g_bytes && idx >= 0) {
            memcpy(overlay, g_va[idx], g_bytes);
            g_prepared = -1;
            rc = 0;
        } else if (!overlay && g_prepared == g_next) {
            g_next = (g_next + 1) % g_nbufs;
            comp_publish(idx, 1);
            rc = 0;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

static int comp_nr_display_draw(const void *buf, uint32_t bytes) {
    if (!buf || bytes < 1920u * 1080u * 3u / 2u) return -1;
    pthread_mutex_lock(&g_lock);
    if (comp_ensure_buffers_locked(1920, 1080, 0) != 0) {
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    int idx = g_next;
    g_next = (g_next + 1) % g_nbufs;
    comp_forget_rows(idx);
    memcpy(g_va[idx], buf, g_bytes);
    comp_finish_write(idx);
    comp_publish(idx, 1);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* Preserve libxrealcomp.so when an app (filemanager, plex) sets LD_PRELOAD for ffmpeg60
 * before exec'ing xreal_miniplay. */
#define COMP_SHIM_PATH "/usrdata/opt/lib/libxrealcomp.so"
int setenv(const char *name, const char *value, int overwrite) {
    static int (*real_setenv)(const char *, const char *, int) = NULL;
    if (!real_setenv) {
        init_real_dlsym();
        if (g_real_dlsym) real_setenv = g_real_dlsym(RTLD_NEXT, "setenv");
    }
    if (!real_setenv) return -1;
    if (strcmp(name, "LD_PRELOAD") == 0 && comp_is_enabled() &&
        !strstr(value, "libxrealcomp.so")) {
        char buf[2048];
        if (value[0]) snprintf(buf, sizeof(buf), "%s:%s", COMP_SHIM_PATH, value);
        else snprintf(buf, sizeof(buf), "%s", COMP_SHIM_PATH);
        return real_setenv(name, buf, overwrite);
    }
    return real_setenv(name, value, overwrite);
}

/* --- dlsym interposition --- */

void *dlsym(void *handle, const char *symbol) {
    init_real_dlsym();
    if (!g_real_dlsym) return NULL;
    void *orig = g_real_dlsym(handle, symbol);
    if (handle == RTLD_NEXT || !comp_is_enabled()) return orig;

    if (strcmp(symbol, "NRDisplayConfigService") == 0) return (void *)comp_nr_display_config;
    if (strcmp(symbol, "NRDisplayDraw") == 0) return (void *)comp_nr_display_draw;
    if (strcmp(symbol, "send_frame_to_osd") == 0) return (void *)comp_send_frame_to_osd;
    if (strcmp(symbol, "get_osd_vb_frame") == 0) return (void *)comp_get_osd_vb_frame;
    if (strcmp(symbol, "put_osd_vb_frame") == 0) return (void *)comp_put_osd_vb_frame;
    if (strcmp(symbol, "enable_osd_vo_layer") == 0) return (void *)comp_enable_osd_vo_layer;
    if (strcmp(symbol, "AR_MPI_VB_CreatePool") == 0) return (void *)comp_vb_create_pool;
    if (strcmp(symbol, "AR_MPI_VB_DestroyPool") == 0) {
        g_real_vb_destroy = orig;
        return (void *)comp_vb_destroy_pool;
    }
    if (strcmp(symbol, "AR_MPI_VO_SetVideoLayerAttr") == 0) {
        g_real_vo_set_layer_attr = orig;
        return (void *)comp_vo_set_layer_attr;
    }
    if (strcmp(symbol, "AR_MPI_VO_SetVideoLayerPos") == 0) {
        g_real_vo_set_layer_pos = orig;
        return (void *)comp_vo_set_layer_pos;
    }
    if (strcmp(symbol, "AR_MPI_VO_SetDisplayBufLen") == 0) {
        g_real_vo_set_buf_len = orig;
        return (void *)comp_vo_set_buf_len;
    }
    if (strcmp(symbol, "AR_MPI_VO_EnableVideoLayer") == 0) {
        g_real_vo_enable_layer = orig;
        return (void *)comp_vo_enable_layer;
    }
    if (strcmp(symbol, "AR_MPI_VO_SetChnAttr") == 0) {
        g_real_vo_set_chn_attr = orig;
        return (void *)comp_vo_set_chn_attr;
    }
    if (strcmp(symbol, "AR_MPI_VO_EnableChn") == 0) {
        g_real_vo_enable_chn = orig;
        return (void *)comp_vo_enable_chn;
    }
    if (strcmp(symbol, "AR_MPI_VO_DisableChn") == 0) {
        g_real_vo_disable_chn = orig;
        return (void *)comp_vo_disable_chn;
    }
    if (strcmp(symbol, "AR_MPI_VO_DisableVideoLayer") == 0) {
        g_real_vo_disable_layer = orig;
        return (void *)comp_vo_disable_layer;
    }
    return orig;
}
