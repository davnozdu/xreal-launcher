/* dp_sharp.h - sharpness of the DP picture in hardware, no CPU or memory traffic.
 *
 * The DP input scaler (dpisp) is a 4-tap polyphase FIR whose table media_service re-reads
 * from a file on every NRDpSetDataFilterModeBsp(mode). A table is 192 records of 16 bytes:
 * three planes (Y,U,V or R,G,B) x 64 phases; a record holds two half-phase tap sets of
 * 5 bytes = four signed 10-bit coefficients for samples n, n-1, n+1, n+2, sum 256.
 * Vendor modes at 1:1: 0 (no table) and 1 = identity, 2..5 = softer and softer.
 * We take the vendor's mode-1 table, add an unsharp term and put the result over the mode-4
 * file with a bind mount (gone after a reboot; the system partition is not written).
 * Measured on live 1080p frames 2026-12-24 (mean |Laplacian| H/V): off 5.47/9.04,
 * mode 2 5.01/8.14, mode 5 3.39/5.28, strength 20 6.64/11.09, strength 40 8.03/13.43. */
#ifndef DP_SHARP_H
#define DP_SHARP_H
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DP_SHARP_DIR "/usr/usrdata/local/factory/tunning/dpvif/dp_scaler_lut_"
enum { DP_LUT_BYTES = 3072, DP_SHARP_MODE = 4, DP_SHARP_LEVELS = 5 };
/* dp_sharp in the launcher config: 0 factory, 1 light, 2 crisp, 3 strong, 4 soft (vendor mode 3) */
static const int k_dp_sharp_strength[DP_SHARP_LEVELS] = {0, 10, 20, 40, 0};

static void dp_taps_get(const uint8_t *b, int c[4]) {
    uint64_t v = 0;
    for (int i = 4; i >= 0; i--) v = v << 8 | b[i];
    for (int i = 0; i < 4; i++) { c[i] = (int)(v >> (10 * i)) & 1023; if (c[i] > 511) c[i] -= 1024; }
}
static void dp_taps_put(uint8_t *b, const int c[4]) {
    uint64_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint64_t)(c[i] & 1023) << (10 * i);
    for (int i = 0; i < 5; i++) b[i] = (uint8_t)(v >> (8 * i));
}
/* 0 = ok, -1 = not the table we know (nothing usable in t) */
static int dp_sharp_table(uint8_t *t, int planes, int s) {
    for (int o = 0; o < DP_LUT_BYTES; o += 16)
        for (int h = 0; h < 2; h++) {
            int c[4];
            uint8_t *b = t + o + h * 5;
            dp_taps_get(b, c);
            if (c[0] + c[1] + c[2] + c[3] != 256) return -1;
            if (o / 1024 >= planes) continue;            /* 4:2:0 chroma: a plain average, keep */
            /* kernel term s(2-3d) for d<1, -s(2-d) for d<2: zero sum at every phase.
             * phase in 1/128 of a sample; +1024 keeps the rounding shift on positive numbers */
            int ph = (o / 16 % 64) * 2 + h;
            c[0] += ((s * (256 - 3 * ph) + 64 + 131072) >> 7) - 1024;
            c[1] -= (s * (128 - ph) + 64) >> 7;
            c[2] += ((s * (3 * ph - 128) + 64 + 131072) >> 7) - 1024;
            c[3] -= (s * ph + 64) >> 7;
            c[ph < 64 ? 0 : 2] += 256 - (c[0] + c[1] + c[2] + c[3]);
            for (int i = 0; i < 4; i++) if (c[i] < -512 || c[i] > 511) return -1;
            dp_taps_put(b, c);
        }
    return 0;
}

#ifdef __linux__
#include <sys/mount.h>
static int dp_sharp_install(int strength) {
    static const char *const fmt[2] = {"yuv420", "rgb888"};
    for (int i = 0; i < 2; i++) {
        uint8_t t[DP_LUT_BYTES + 1];
        char src[160], dst[160], own[64];
        snprintf(src, sizeof src, DP_SHARP_DIR "direct_mode_1_%s.bin", fmt[i]);
        snprintf(dst, sizeof dst, DP_SHARP_DIR "mode_4_%s.bin", fmt[i]);
        snprintf(own, sizeof own, "/tmp/dp-sharp-%s.bin", fmt[i]);
        int fd = open(src, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return -1;
        ssize_t n = read(fd, t, sizeof t);
        close(fd);
        if (n != DP_LUT_BYTES || dp_sharp_table(t, i ? 3 : 1, strength)) return -1;
        /* same inode every time: the mount below then shows the new contents */
        fd = open(own, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) return -1;
        n = write(fd, t, DP_LUT_BYTES);
        close(fd);
        if (n != DP_LUT_BYTES) return -1;
        struct stat a, b;
        if (stat(own, &a) || stat(dst, &b)) return -1;
        if ((a.st_dev != b.st_dev || a.st_ino != b.st_ino) && mount(own, dst, NULL, MS_BIND, NULL)) return -1;
    }
    return 0;
}
/* set_mode = NRDpSetDataFilterModeBsp. Returns the vendor mode now asked for, -1 on error. */
static int dp_sharp_apply(int (*set_mode)(int), int level) {
    int mode = 0;
    if (!set_mode) return -1;
    if (level < 0 || level >= DP_SHARP_LEVELS) level = 0;
    if (level == 4) mode = 3;
    else if (level > 0) mode = dp_sharp_install(k_dp_sharp_strength[level]) ? 0 : DP_SHARP_MODE;
    if (set_mode(mode)) return -1;
    return level && !mode ? -1 : mode;
}
#endif
#endif
