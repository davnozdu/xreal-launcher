/* OSD output for the XREAL One Pro launcher.
 *
 * The layer setup is taken from the proven player build (xreal-one-pro-player):
 * 1920x1080 frame in the OSD video layer, RGB565 with the VO scaler path so the
 * layer runs at the panel rate, MMZ-cached buffers, two eyes fed from the same
 * frame. No video, no YUV path - the launcher only draws UI. */

#include "osd.h"
#include "xreal_frame.h"
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>

#include <dlfcn.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "font8x8_basic.h"
#include "font8x8_cyr.h"

_Static_assert(offsetof(struct display_frame, plane_stride) == 0x5c, "display stride ABI");
_Static_assert(offsetof(struct display_frame, phys_addr) == 0xf0, "display phys ABI");
_Static_assert(offsetof(struct display_frame, pixels) == 0x120, "display buffer ABI");
_Static_assert(sizeof(struct display_frame) == 0x2a8, "display frame ABI");
_Static_assert(sizeof(struct display_pool_config) == 40, "display pool ABI");

static const int layer_ids[] = {1, 17};

static inline uint32_t *pixels_of(struct osd *d) {
    return d->cached_pixels[d->current] ? d->cached_pixels[d->current] : d->frames[d->current].pixels;
}

int osd_use_compositor = 0;

#define COMP_Y (OSD_WIDTH * OSD_HEIGHT)
#define COMP_BYTES (COMP_Y * 3 / 2)

static int mpi_sys_init_retry(int (*init)(void)) {
    if (!init) return -1;
    for (int attempt = 0; attempt < 15; attempt++) {
        if (init() == 0) return 0;
        usleep(50000);
    }
    return -1;
}

static int comp_open(struct osd *d) {
    memset(d, 0, sizeof(*d));
    d->pool = -1;
    /* Load libdisplayservice.so FIRST with RTLD_GLOBAL: libmpi_sys.so depends on
     * symbols brought in by libdisplayservice.so, so opening libmpi_sys.so first
     * failed with NULL on the very first menu open after boot. */
    void *ds = dlopen("/lib/libdisplayservice.so", RTLD_NOW | RTLD_GLOBAL);
    void *lib = dlopen("/usr/lib/libmpi_sys.so", RTLD_NOW | RTLD_GLOBAL);
    void *sym_src = lib ? lib : ds;
    int (*init)(void) = ds ? dlsym(ds, "AR_MPI_SYS_Init") : NULL;
    int (*alloc)(uint64_t *, void **, const char *, const char *, uint32_t) =
        sym_src ? dlsym(sym_src, "AR_MPI_SYS_MmzAlloc_Cached") : NULL;
    d->mmz_free = sym_src ? dlsym(sym_src, "AR_MPI_SYS_MmzFree") : NULL;
    d->mmz_flush = sym_src ? dlsym(sym_src, "AR_MPI_SYS_MmzFlushCache") : NULL;
    if (!init || !alloc || !d->mmz_free || !d->mmz_flush || mpi_sys_init_retry(init) != 0) {
        printf("osd: compositor API unavailable (ds=%p lib=%p init=%p alloc=%p)\n",
               ds, lib, (void *)init, (void *)alloc);
        fflush(stdout);
        return -1;
    }
    d->compositor = 1;
    d->width = OSD_WIDTH;
    d->height = OSD_HEIGHT;
    d->rgb565 = 1;
    d->num_buffers = 1;
    d->frame_bytes = (uint32_t)(OSD_WIDTH * OSD_HEIGHT * 2);
    d->cached_pixels[0] = malloc(d->frame_bytes);   /* drawing surface: plain RAM */
    if (!d->cached_pixels[0]) return -1;
    memset(d->cached_pixels[0], 0, d->frame_bytes);
    /* 3 YUV buffers (9 MB MMZ, less than the 3 x 4 MB RGB565 OSD pool): dpgdc scans one,
     * may still hold the previous one, we write the third. Retry briefly while dpgdc
     * releases pool 6 after dp_show(0). */
    for (int i = 0; i < 3; i++) {
        int aok = 0;
        for (int attempt = 0; attempt < 10; attempt++) {
            if (alloc(&d->comp_pa[i], &d->comp_va[i], "LauncherYUV", NULL, COMP_BYTES) == 0 && d->comp_va[i]) {
                aok = 1;
                break;
            }
            usleep(30000);
        }
        if (!aok) {
            puts("osd: compositor MMZ alloc failed");
            osd_close(d);
            return -1;
        }
        d->comp_n++;
        memset(d->comp_va[i], 0x00, COMP_Y);
        memset((uint8_t *)d->comp_va[i] + COMP_Y, 0x80, COMP_Y / 2);
        d->mmz_flush(d->comp_pa[i], d->comp_va[i], COMP_BYTES);
    }
    int fd = open(XREAL_FRAME_SHM, O_RDWR | O_CREAT, 0644);
    if (fd < 0 || ftruncate(fd, 4096) != 0) {
        if (fd >= 0) close(fd);
        osd_close(d);
        return -1;
    }
    void *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) {
        osd_close(d);
        return -1;
    }
    d->comp_shm = m;
    printf("osd: compositor ready (3 x %u KB MMZ)\n", (unsigned)(COMP_BYTES / 1024));
    fflush(stdout);
    return 0;
}

static void comp_publish(struct osd *d, int idx, int active) {
    struct xreal_frame_shm *f = d->comp_shm;
    if (!f) return;
    f->seq++;   /* odd: being updated */
    __sync_synchronize();
    f->magic = XREAL_FRAME_MAGIC;
    f->pid = (int32_t)getpid();
    f->w = OSD_WIDTH;
    f->h = OSD_HEIGHT;
    f->stride_y = OSD_WIDTH;
    f->stride_c = OSD_WIDTH / 2;
    if (idx >= 0) {
        f->pa_y = (uint32_t)d->comp_pa[idx];
        f->pa_u = (uint32_t)(d->comp_pa[idx] + COMP_Y);
        f->pa_v = (uint32_t)(d->comp_pa[idx] + COMP_Y + COMP_Y / 4);
        f->frame++;
    }
    f->active = (uint32_t)active;
    __sync_synchronize();
    f->seq++;
}

/* RGB565 -> YUV420P (BT.601 full range) for rows [y0..y1) */
static void comp_convert_rows(const uint16_t *src, uint8_t *yp, uint8_t *up, uint8_t *vp, int y0, int y1) {
    if (y0 < 0) y0 = 0;
    if (y1 > OSD_HEIGHT) y1 = OSD_HEIGHT;
    y0 &= ~1;
    for (int y = y0; y < y1; y++) {
        const uint16_t *row = src + (size_t)y * OSD_WIDTH;
        uint8_t *yo = yp + (size_t)y * OSD_WIDTH;
        int chroma = !(y & 1);
        uint8_t *uo = up + (size_t)(y / 2) * (OSD_WIDTH / 2), *vo = vp + (size_t)(y / 2) * (OSD_WIDTH / 2);
        for (int x = 0; x < OSD_WIDTH; x++) {
            uint16_t p = row[x];
            int r = (((p >> 11) & 31) * 527 + 23) >> 6;
            int g = (((p >> 5) & 63) * 259 + 33) >> 6;
            int b = ((p & 31) * 527 + 23) >> 6;
            yo[x] = (uint8_t)(((77 * r + 150 * g + 29 * b + 128) >> 8));
            if (chroma && !(x & 1)) {
                int cu = ((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128;
                int cv = ((128 * r - 107 * g - 21 * b + 128) >> 8) + 128;
                uo[x >> 1] = (uint8_t)(cu > 255 ? 255 : cu);
                vo[x >> 1] = (uint8_t)(cv > 255 ? 255 : cv);
            }
        }
    }
}

static void comp_convert(const uint16_t *src, uint8_t *yp, uint8_t *up, uint8_t *vp) {
    comp_convert_rows(src, yp, up, vp, 0, OSD_HEIGHT);
}

static int osd_open_layer(struct osd *d, int rgb565, int dp) {
    if (osd_use_compositor) return comp_open(d);
    memset(d, 0, sizeof(*d));
    d->pool = -1;
    void *lib = dlopen("/lib/libdisplayservice.so", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) {
        printf("osd: cannot load libdisplayservice: %s\n", dlerror());
        return -1;
    }

    int (*init)(void) = dlsym(lib, "AR_MPI_SYS_Init");
    int (*set_screen)(int) = dlsym(lib, "NRDisplaySetScreenEnableBsp");
    int (*create_pool)(struct display_pool_config *) = dlsym(lib, "AR_MPI_VB_CreatePool");
    int (*allocate)(struct display_frame *) = dlsym(lib, "get_osd_vb_frame");
    int (*enable)(int, int, int, int, int, int) = dlsym(lib, "enable_osd_vo_layer");
    int (*set_layer_attr)(int, const void *) = dlsym(lib, "AR_MPI_VO_SetVideoLayerAttr");
    int (*set_layer_pos)(int, const void *) = dlsym(lib, "AR_MPI_VO_SetVideoLayerPos");
    int (*set_buf_len)(int, uint32_t) = dlsym(lib, "AR_MPI_VO_SetDisplayBufLen");
    int (*enable_layer)(int) = dlsym(lib, "AR_MPI_VO_EnableVideoLayer");
    int (*set_chn_attr)(int, int, const void *) = dlsym(lib, "AR_MPI_VO_SetChnAttr");
    int (*enable_chn)(int, int) = dlsym(lib, "AR_MPI_VO_EnableChn");
    d->destroy_pool = dlsym(lib, "AR_MPI_VB_DestroyPool");
    d->free_frame = dlsym(lib, "put_osd_vb_frame");
    d->disable_channel = dlsym(lib, "AR_MPI_VO_DisableChn");
    d->disable_layer = dlsym(lib, "AR_MPI_VO_DisableVideoLayer");
    d->send = dlsym(lib, "send_frame_to_osd");
    if (!init || !create_pool || !allocate || !enable || !d->destroy_pool || !d->free_frame ||
        !d->disable_channel || !d->disable_layer || !d->send || mpi_sys_init_retry(init) != 0) {
        puts("osd: display API unavailable");
        return -1;
    }
    /* Ensure Sony Micro-OLED panels stay powered on when Pilot has been unloaded. */
    if (set_screen) (void)set_screen(1);

    int can_vo_scale = (set_layer_attr && set_layer_pos && enable_layer && set_chn_attr && enable_chn);
    d->width = dp ? 1024 : OSD_WIDTH;
    d->height = dp ? 800 : OSD_HEIGHT;
    d->rgb565 = (rgb565 && can_vo_scale) ? 1 : 0;
    uint32_t format = d->rgb565 ? OSD_FORMAT_RGB565 : OSD_FORMAT_ARGB;
    uint32_t bpp = d->rgb565 ? 2u : 4u;
    d->frame_bytes = (uint32_t)d->width * (uint32_t)d->height * bpp;
    d->num_buffers = (dp || d->rgb565) ? OSD_MAX_BUFFERS : 2;

    struct display_pool_config cfg = {.block_size = d->frame_bytes, .block_count = (uint32_t)d->num_buffers};
    d->pool = create_pool(&cfg);
    if (d->pool < 0 && d->num_buffers > 2) {
        d->num_buffers = 2;
        cfg.block_count = 2;
        d->pool = create_pool(&cfg);
    }
    if (d->pool < 0) {
        puts("osd: cannot create the buffer pool");
        return -1;
    }

    void *hal = dlopen("/usr/lib/libhal_sys.so", RTLD_LAZY | RTLD_GLOBAL);
    if (hal) {
        d->mmap_cache = dlsym(hal, "ar_hal_sys_mmap_cache");
        d->munmap_cache = dlsym(hal, "ar_hal_sys_munmap");
        d->flush_cache = dlsym(hal, "ar_hal_sys_mmz_flush_cache");
        d->flush_cache_pa = dlsym(hal, "ar_hal_sys_mmz_flush_cache_pa");
    }

    int cached_ok = 0;
    for (int i = 0; i < d->num_buffers; i++) {
        struct display_frame *frame = &d->frames[i];
        *frame = (struct display_frame){
            .width = (uint32_t)d->width, .height = (uint32_t)d->height, .format = format,
            .stride = (uint32_t)d->width, .size = d->frame_bytes, .pool = (uint32_t)d->pool,
        };
        if (allocate(frame) != 0) {
            puts("osd: cannot allocate a frame");
            return -1;
        }
        d->allocated++;
        if (dp || d->rgb565) frame->plane_stride = (((uint32_t)d->width * bpp) + 127u) & ~127u;
        if (!frame->pixels || frame->pixels == (void *)-1) {
            puts("osd: cannot map the frame");
            return -1;
        }
        if (d->mmap_cache && d->munmap_cache && (d->flush_cache || d->flush_cache_pa) &&
            frame->phys_addr >= 0x33000000ULL && frame->phys_addr < 0x40000000ULL) {
            void *cached = d->mmap_cache(frame->phys_addr, d->frame_bytes);
            if (cached && cached != (void *)-1) {
                d->cached_pixels[i] = (uint32_t *)cached;
                cached_ok++;
            }
        }
    }

    for (int eye = 0; eye < 2; eye++) {
        d->enabled++;
        int ok = 0;
        if (can_vo_scale) {
            uint8_t attr[0x68] = {0};
            uint32_t w = d->width, h = d->height;
            float fps = 120.0f;
            uint32_t stride = ((w * bpp) + 127u) & ~127u;
            uint32_t one = 1;
            int32_t pos[2] = {(OSD_WIDTH - d->width)/2, (OSD_HEIGHT - d->height)/2};
            uint32_t chn[5] = {0, 0, 0, w, h};
            int layer = layer_ids[eye];
            memcpy(attr + 0x08, &w, 4);
            memcpy(attr + 0x0c, &h, 4);
            memcpy(attr + 0x10, &w, 4);
            memcpy(attr + 0x14, &h, 4);
            memcpy(attr + 0x18, &fps, 4);
            memcpy(attr + 0x1c, &format, 4);
            memcpy(attr + 0x34, &stride, 4);
            memcpy(attr + 0x64, &one, 4);
            d->disable_channel(layer, 0);
            d->disable_layer(layer);
            if (set_buf_len && d->num_buffers >= 3) set_buf_len(layer, 2);
            int r_attr = set_layer_attr(layer, attr);
            int r_pos = r_attr == 0 ? set_layer_pos(layer, pos) : -1;
            int r_en = r_pos == 0 ? enable_layer(layer) : -1;
            int r_chn = r_en == 0 ? set_chn_attr(layer, 0, chn) : -1;
            int r_ech = r_chn == 0 ? enable_chn(layer, 0) : -1;
            if (r_ech == 0) {
                ok = 1;
            } else {
                printf("osd: VO setup eye %d failed: attr=%d pos=%d en=%d chn=%d ech=%d\n",
                       eye, r_attr, r_pos, r_en, r_chn, r_ech);
            }
        }
        if (!ok && enable(eye, (OSD_WIDTH - d->width)/2, (OSD_HEIGHT - d->height)/2, d->width, d->height, OSD_FORMAT_ARGB) != 0) {
            printf("osd: cannot enable layer %d\n", eye);
            return -1;
        }
    }

    printf("osd: ready %dx%d %s, buffers=%d cached=%d/%d\n", d->width, d->height,
           d->rgb565 ? "RGB565" : "ARGB8888", d->num_buffers, cached_ok, d->num_buffers);
    fflush(stdout);
    return 0;
}

int osd_open(struct osd *d, int rgb565) {
    return osd_open_layer(d, rgb565, 0);
}

int osd_open_dp(struct osd *d) {
    return osd_open_layer(d, 0, 1);
}

void osd_init_headless(struct osd *d, void *buf, int width, int height, int rgb565) {
    memset(d, 0, sizeof(*d));
    d->headless = 1;
    d->width = width;
    d->height = height;
    d->rgb565 = rgb565 ? 1 : 0;
    d->num_buffers = 1;
    d->current = 0;
    d->pool = -1;
    d->cached_pixels[0] = (uint32_t *)buf;
    d->frame_bytes = (uint32_t)width * (uint32_t)height * (rgb565 ? 2u : 4u);
}

int osd_present(struct osd *d) {
    if (d->headless) return 0;
    if (d->compositor) {
        int i = d->comp_next;
        d->comp_next = (d->comp_next + 1) % d->comp_n;
        uint8_t *yp = d->comp_va[i];
        comp_convert((const uint16_t *)d->cached_pixels[0], yp, yp + COMP_Y, yp + COMP_Y + COMP_Y / 4);
        d->mmz_flush(d->comp_pa[i], d->comp_va[i], COMP_BYTES);
        comp_publish(d, i, 1);
        return 0;
    }
    struct display_frame *frame = &d->frames[d->current];
    if (d->cached_pixels[d->current]) {
        int rc = -1;
        if (d->flush_cache) rc = d->flush_cache(frame->phys_addr, d->cached_pixels[d->current], d->frame_bytes);
        if (rc != 0 && d->flush_cache_pa) rc = d->flush_cache_pa(frame->phys_addr, d->frame_bytes);
    }
    int left = d->send(0, frame);
    int right = d->send(1, frame);
    if (left || right) {
        printf("osd: submit failed left=%d right=%d\n", left, right);
        return -1;
    }
    /* Advance like the player does: the VO only picks up a frame when a
     * different buffer arrives, so re-sending the same one leaves the screen
     * frozen on the first image while the drawing code happily updates it. */
    d->current = (d->current + 1) % d->num_buffers;
    return 0;
}

void osd_sync_comp_bg(struct osd *d) {
    if (!d || d->headless || !d->compositor || d->comp_n < 2) return;
    int last = (d->comp_next + d->comp_n - 1) % d->comp_n;
    for (int i = 0; i < d->comp_n; i++) {
        if (i == last) continue;
        memcpy(d->comp_va[i], d->comp_va[last], COMP_BYTES);
        d->mmz_flush(d->comp_pa[i], d->comp_va[i], COMP_BYTES);
    }
}

int osd_present_band(struct osd *d, int y0, int y1) {
    if (!d || d->headless) return 0;
    if (!d->compositor) return osd_present(d);
    if (y0 < 0) y0 = 0;
    if (y1 > OSD_HEIGHT) y1 = OSD_HEIGHT;
    y0 &= ~1;
    int i = d->comp_next;
    d->comp_next = (d->comp_next + 1) % d->comp_n;
    uint8_t *yp = d->comp_va[i];
    uint8_t *up = yp + COMP_Y;
    uint8_t *vp = up + COMP_Y / 4;
    comp_convert_rows((const uint16_t *)d->cached_pixels[0], yp, up, vp, y0, y1);
    /* Flush only the modified Y, U, V row bands */
    uint32_t y_off = (uint32_t)y0 * OSD_WIDTH;
    uint32_t y_len = (uint32_t)(y1 - y0) * OSD_WIDTH;
    uint32_t c_off = (uint32_t)(y0 / 2) * (OSD_WIDTH / 2);
    uint32_t c_len = (uint32_t)((y1 - y0 + 1) / 2) * (OSD_WIDTH / 2);
    d->mmz_flush(d->comp_pa[i] + y_off, yp + y_off, y_len);
    d->mmz_flush(d->comp_pa[i] + COMP_Y + c_off, up + c_off, c_len);
    d->mmz_flush(d->comp_pa[i] + COMP_Y + COMP_Y / 4 + c_off, vp + c_off, c_len);
    comp_publish(d, i, 1);
    return 0;
}

void osd_close(struct osd *d) {
    if (d->compositor) {
        if (d->comp_shm) {
            comp_publish(d, -1, 0);
            usleep(60000);   /* dpgdc drops the frames before we free them (it polls every 4 ms) */
            munmap(d->comp_shm, 4096);
            d->comp_shm = NULL;
        }
        for (int i = 0; i < d->comp_n; i++) d->mmz_free(d->comp_pa[i], d->comp_va[i]);
        d->comp_n = 0;
        free(d->cached_pixels[0]);
        d->cached_pixels[0] = NULL;
        d->compositor = 0;
        return;
    }
    for (int i = 0; i < d->enabled; i++) {
        if (d->disable_channel) d->disable_channel(layer_ids[i], 0);
        if (d->disable_layer) d->disable_layer(layer_ids[i]);
    }
    for (int i = 0; i < OSD_MAX_BUFFERS; i++) {
        if (d->cached_pixels[i] && d->munmap_cache) {
            d->munmap_cache(d->cached_pixels[i], d->frame_bytes);
            d->cached_pixels[i] = NULL;
        }
    }
    for (int i = 0; i < d->allocated; i++) d->free_frame(&d->frames[i]);
    if (d->pool >= 0 && d->destroy_pool) d->destroy_pool(d->pool);
    d->pool = -1;
    d->allocated = 0;
    d->enabled = 0;
}

void osd_clear_alpha(struct osd *d) {
    if (!d || !pixels_of(d)) return;
    memset(pixels_of(d), 0, d->frame_bytes);
}

void osd_dim_alpha(struct osd *d, uint8_t alpha) {
    if (!d || !pixels_of(d)) return;
    if (d->rgb565) { memset(pixels_of(d), 0, d->frame_bytes); return; }
    uint32_t col = ((uint32_t)alpha) << 24;
    uint32_t *px = pixels_of(d);
    size_t n = (size_t)d->width * (size_t)d->height;
    for (size_t i = 0; i < n; i++) px[i] = col;
}

void osd_fill(struct osd *d, int x, int y, int width, int height, uint8_t shade) {
    if (x < 0) { width += x; x = 0; }
    if (y < 0) { height += y; y = 0; }
    if (x + width > d->width) width = d->width - x;
    if (y + height > d->height) height = d->height - y;
    if (width <= 0 || height <= 0) return;
    if (d->rgb565) {
        uint16_t color = (uint16_t)(((shade >> 3) << 11) | ((shade >> 2) << 5) | (shade >> 3));
        uint16_t *px = (uint16_t *)pixels_of(d);
        for (int row = y; row < y + height; row++) {
            uint16_t *line = px + row * d->width + x;
            for (int col = 0; col < width; col++) line[col] = color;
        }
        return;
    }
    uint32_t color = 0xff000000u | (uint32_t)shade * 0x010101u;
    uint32_t *px = pixels_of(d);
    for (int row = y; row < y + height; row++) {
        uint32_t *line = px + row * d->width + x;
        for (int col = 0; col < width; col++) line[col] = color;
    }
}

void osd_box(struct osd *d, int x, int y, int width, int height, int r, int g, int b) {
    if (x < 0) { width += x; x = 0; }
    if (y < 0) { height += y; y = 0; }
    if (x + width > d->width) width = d->width - x;
    if (y + height > d->height) height = d->height - y;
    if (width <= 0 || height <= 0) return;
    if (r < 0) r = 0; if (r > 255) r = 255;
    if (g < 0) g = 0; if (g > 255) g = 255;
    if (b < 0) b = 0; if (b > 255) b = 255;
    if (d->rgb565) {
        uint16_t color = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        uint16_t *px = (uint16_t *)pixels_of(d);
        for (int row = y; row < y + height; row++) {
            uint16_t *line = px + row * d->width + x;
            for (int col = 0; col < width; col++) line[col] = color;
        }
        return;
    }
    uint32_t color = 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    uint32_t *px = pixels_of(d);
    for (int row = y; row < y + height; row++) {
        uint32_t *line = px + row * d->width + x;
        for (int col = 0; col < width; col++) line[col] = color;
    }
}

void osd_blit_565(struct osd *d, int x, int y, int w, int h, const uint16_t *src, int sw, int sh) {
    if (!src || sw <= 0 || sh <= 0 || w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w, y1 = y + h;
    if (x1 > d->width) x1 = d->width;
    if (y1 > d->height) y1 = d->height;
    if (x1 <= x0 || y1 <= y0) return;

    /* Строки считаем в единицах самого буфера: uint16_t для RGB565 и uint32_t
     * для ARGB, иначе строки съезжают и картинка размазывается. */
    if (d->rgb565) {
        uint16_t *base = (uint16_t *)pixels_of(d);
        for (int row = y0; row < y1; row++) {
            int sy = (int)((long)(row - y) * sh / h);
            if (sy >= sh) sy = sh - 1;
            const uint16_t *srow = src + (size_t)sy * (size_t)sw;
            uint16_t *line = base + (size_t)row * (size_t)d->width;
            for (int col = x0; col < x1; col++) {
                int sx = (int)((long)(col - x) * sw / w);
                if (sx >= sw) sx = sw - 1;
                line[col] = srow[sx];
            }
        }
        return;
    }

    uint32_t *base = (uint32_t *)pixels_of(d);
    for (int row = y0; row < y1; row++) {
        int sy = (int)((long)(row - y) * sh / h);
        if (sy >= sh) sy = sh - 1;
        const uint16_t *srow = src + (size_t)sy * (size_t)sw;
        uint32_t *line = base + (size_t)row * (size_t)d->width;
        for (int col = x0; col < x1; col++) {
            int sx = (int)((long)(col - x) * sw / w);
            if (sx >= sw) sx = sw - 1;
            uint16_t v = srow[sx];
            int r = (v >> 11) & 0x1f, g = (v >> 5) & 0x3f, b = v & 0x1f;
            r = (r << 3) | (r >> 2);
            g = (g << 2) | (g >> 4);
            b = (b << 3) | (b >> 2);
            line[col] = 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
}

/* Один глиф 8x8 из нужной таблицы. */
static const unsigned char *glyph_for(unsigned cp) {
    if (cp < 128) return font8x8_basic[cp & 0x7f];
    if (cp >= FONT8X8_CYR_FIRST && cp <= FONT8X8_CYR_LAST) return font8x8_cyr[cp - FONT8X8_CYR_FIRST];
    return font8x8_basic['?' & 0x7f];
}

void osd_text(struct osd *d, int x, int y, const char *text, int scale, int max_chars) {
    if (scale < 1) scale = 1;
    const unsigned char *c = (const unsigned char *)text;
    int cell = 8 * scale;
    for (int i = 0; *c && (max_chars <= 0 || i < max_chars); i++, x += cell + scale) {
        unsigned cp = *c++;
        if (cp >= 0x80) {
            int extra = 0;
            if ((cp & 0xe0) == 0xc0) { cp &= 0x1fu; extra = 1; }
            else if ((cp & 0xf0) == 0xe0) { cp &= 0x0fu; extra = 2; }
            else if ((cp & 0xf8) == 0xf0) { cp &= 0x07u; extra = 3; }
            else cp = '?';
            while (extra-- > 0 && (*c & 0xc0) == 0x80) cp = (cp << 6) | (*c++ & 0x3fu);
        }
        if (cp == ' ') continue;
        const unsigned char *glyph = glyph_for(cp);
        for (int row = 0; row < 8; row++) {
            for (int col = 0; col < 8; col++) {
                if ((glyph[row] >> col) & 1) {
                    osd_fill(d, x + col * scale, y + row * scale, scale, scale, 235);
                }
            }
        }
    }
}
