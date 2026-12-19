#ifndef XREAL_OSD_H
#define XREAL_OSD_H

#include <stdint.h>

/* Kuiper-9411 firmware ABI (extracted from the working player build). */
enum {
    OSD_WIDTH = 1920,
    OSD_HEIGHT = 1080,
    OSD_FORMAT_ARGB = 11,
    OSD_FORMAT_RGB565 = 2,
    OSD_MAX_BUFFERS = 3,
};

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

struct osd {
    struct display_frame frames[OSD_MAX_BUFFERS];
    uint32_t *cached_pixels[OSD_MAX_BUFFERS];
    int width, height;
    int rgb565;
    uint32_t frame_bytes;
    int pool, num_buffers, allocated, enabled, current;
    int headless;   /* 1 = рисуем в обычную память, на экран не выводим */
    int (*destroy_pool)(int);
    int (*free_frame)(struct display_frame *);
    int (*disable_channel)(int, int);
    int (*disable_layer)(int);
    int (*send)(int, struct display_frame *);
    void *(*mmap_cache)(uint64_t, uint32_t);
    int (*munmap_cache)(void *, uint32_t);
    int (*flush_cache)(uint64_t, void *, uint32_t);
    int (*flush_cache_pa)(uint64_t, uint32_t);
    /* compositor mode (Pilot-free DP host): draw into RAM, present = YUV420P into MMZ
     * buffers handed to dpgdc through /dev/shm/xreal_frame, no VO/OSD layers */
    int compositor;
    uint64_t comp_pa[3];
    void *comp_va[3];
    int comp_n, comp_next;
    void *comp_shm;
    int (*mmz_free)(uint64_t, void *);
    int (*mmz_flush)(uint64_t, void *, uint32_t);
};

/* 1 = osd_open() uses the compositor path (set by the launcher on the DP host) */
extern int osd_use_compositor;

int osd_open_dp(struct osd *d);
int osd_open(struct osd *d, int rgb565);
/* Отрисовка в обычную память (снимок): слои и панель не трогаются. */
void osd_init_headless(struct osd *d, void *buf, int width, int height, int rgb565);
void osd_close(struct osd *d);
int osd_present(struct osd *d);
/* Fast partial-band present for interactive overlays (e.g. keyboard in bottom 30%):
 * call osd_sync_comp_bg(d) once after the initial full osd_present(d), then
 * osd_present_band(d, y0, y1) only converts & flushes rows [y0..y1]. */
void osd_sync_comp_bg(struct osd *d);
int osd_present_band(struct osd *d, int y0, int y1);
void osd_fill(struct osd *d, int x, int y, int width, int height, uint8_t shade);
void osd_clear_alpha(struct osd *d);
void osd_dim_alpha(struct osd *d, uint8_t alpha);
void osd_text(struct osd *d, int x, int y, const char *text, int scale, int max_chars);
/* RGB-заливка (внутри приводится к формату слоя). */
void osd_box(struct osd *d, int x, int y, int width, int height, int r, int g, int b);
/* Масштабирует RGB565-картинку sw x sh в прямоугольник w x h. */
void osd_blit_565(struct osd *d, int x, int y, int w, int h, const uint16_t *src, int sw, int sh);

#endif
