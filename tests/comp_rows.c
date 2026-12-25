/* libxrealcomp: converting only the changed rows gives the same picture as converting all.
 * Runs on the glasses: zig cc -target aarch64-linux-gnu.2.17 -mcpu=cortex_a53 -O2 -o comp_rows tests/comp_rows.c -ldl -lpthread */
#include "../dp/libxrealcomp.c"
#include <time.h>

static double ms(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

static void full(const void *px, int fmt, uint32_t w, uint32_t h, uint32_t st, uint8_t *o) {
    if (fmt == OSD_FORMAT_RGB565) convert_rgb565_yuv420p(px, w, 0, h, st, o, o + w * h, o + w * h * 5 / 4);
    else convert_bgra_yuv420p(px, w, 0, h, st, o, o + w * h, o + w * h * 5 / 4);
}

static int same(int fmt, uint32_t w, uint32_t h, uint32_t st) {
    uint32_t bpp = fmt == OSD_FORMAT_RGB565 ? 2 : 4, size = w * h * 3 / 2, bad = 0;
    uint8_t *px = malloc(st * h * bpp), *want = malloc(size), *buf[3];
    for (uint32_t i = 0; i < st * h * bpp; i++) px[i] = rand();
    memset(g_row_sum, 0, sizeof(g_row_sum));
    for (int i = 0; i < 3; i++) memset(buf[i] = malloc(size), 0x5a, size);
    for (int n = 0; n < 40; n++) {
        for (int k = rand() % 4; k > 0; k--) {   /* rectangles and single pixels, some frames unchanged */
            uint32_t y = rand() % h, x = rand() % (w * bpp), rows = rand() % 3 ? 1 : rand() % (h - y) + 1;
            for (uint32_t r = y; r < y + rows; r++) px[r * st * bpp + x] ^= 1 + rand() % 255;
        }
        uint8_t *o = buf[n % 3];
        convert_changed_rows(px, fmt, w, h, st, o, o + w * h, o + w * h * 5 / 4, g_row_sum[n % 3]);
        full(px, fmt, w, h, st, want);
        if (memcmp(o, want, size)) bad++;
    }
    printf("fmt %d %ux%u stride %u: %u of 40 frames differ\n", fmt, w, h, st, bad);
    free(px); free(want); for (int i = 0; i < 3; i++) free(buf[i]);
    return bad;
}

static void timing(int fmt) {
    uint32_t w = 1920, h = 1080, bpp = fmt == OSD_FORMAT_RGB565 ? 2 : 4;
    uint8_t *px = malloc(w * h * bpp), *o = malloc(w * h * 3 / 2);
    memset(px, 7, w * h * bpp);
    double t = ms(); for (int i = 0; i < 10; i++) { full(px, fmt, w, h, w, o); __asm__ volatile("" ::: "memory"); }
    printf("fmt %d: all rows, old way %.1f ms;", fmt, (ms() - t) / 10);
    int part[] = {1080, 540, 200, 0};
    for (int k = 0; k < 4; k++) {
        double sum = 0;
        for (int i = 0; i < 10; i++) {
            for (int r = 0; r < part[k]; r++) px[r * w * bpp] ^= 1 + i;
            t = ms(); convert_changed_rows(px, fmt, w, h, w, o, o + w * h, o + w * h * 5 / 4, g_row_sum[0]); sum += ms() - t;
        }
        printf(" %d changed %.1f ms;", part[k], sum / 10);
    }
    printf("\n"); free(px); free(o);
}

int main(void) {
    int bad = same(OSD_FORMAT_RGB565, 1920, 1080, 1920) + same(OSD_FORMAT_ARGB, 1920, 1080, 1920) +
              same(OSD_FORMAT_RGB565, 1280, 720, 1300) + same(OSD_FORMAT_ARGB, 1000, 562, 1024);
    timing(OSD_FORMAT_RGB565); timing(OSD_FORMAT_ARGB);
    printf(bad ? "FAIL\n" : "OK\n");
    return bad != 0;
}
