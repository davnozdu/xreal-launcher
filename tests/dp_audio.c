/* Silent ARM test, no ALSA device needed. */
#include "../src/audio/shim.c"
#include <time.h>
#include <assert.h>

static long ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec*1000000000L+t.tv_nsec;
}
int main(void) {
    struct dp_audio a = {0};
    struct xreal_spatial ref = {0};
    int32_t x[256], y[256];
    unsigned seed = 42;
    long cost = 0;
    for (int b = 0; b < 4000; b++) {
        a.enabled = b >= 10 && b < 3900;
        for (int i = 0; i < 256; i++)
            x[i] = y[i] = (int32_t)(seed = seed*1664525u+1013904223u);
        long start = ns();
        dp_process(&a, x, 128);
        if (a.enabled) cost += ns()-start;
        if (a.enabled) spatial_render(&ref, y, 128, 2, 0, 1);
        if (b < 10 || (b >= 18 && b < 3900) || b >= 3908)
            for (int i = 0; i < 256; i++) assert(x[i] == y[i]);
    }
    /* worst case: the head never stops, new filters every 20 ms */
    struct dp_audio m = {.enabled = 1, .mix = 960};
    long moving = 0, peak = 0;
    for (int b = 0; b < 4000; b++) {
        for (int i = 0; i < 256; i++) x[i] = (int32_t)(seed = seed*1664525u+1013904223u);
        long start = ns();
        if (b % 8 == 0) m.yaw.yaw = (b / 4) % 90;
        m.yaw.tracked = 1; m.yaw.wait = 1 << 30; m.yaw.retry = 1 << 30;
        spatial_render(&m.spatial, x, 128, 2, m.yaw.yaw, 0);
        long c = ns()-start;
        moving += c; if (c > peak) peak = c;
    }
    printf("head turning: %ld us per 128 frames, worst %ld us (period 2667)\n", moving/4000000, peak/1000);
    printf("DP test passed, %ld us per 128 frames\n", cost/3890000);
    return 0;
}
