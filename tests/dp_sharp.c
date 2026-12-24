/* cc -o t tests/dp_sharp.c && ./t [vendor direct_mode_1_yuv420.bin] */
#include <assert.h>
#include "../dp/dp_sharp.h"
int main(int c, char **v) {
    uint8_t t[DP_LUT_BYTES] = {0}, o[DP_LUT_BYTES];
    int k[4];
    if (c > 1) { FILE *f = fopen(v[1], "rb"); assert(f && fread(t, 1, sizeof t, f) == sizeof t); fclose(f); }
    else for (int i = 0; i < DP_LUT_BYTES; i += 16) for (int h = 0; h < 2; h++) { int id[4] = {256, 0, 0, 0}; dp_taps_put(t + i + h * 5, id); }
    memcpy(o, t, sizeof t);
    assert(!dp_sharp_table(t, 1, 0) && !memcmp(o, t, sizeof t));      /* strength 0 = the vendor table */
    for (int l = 1; l <= 3; l++) {
        int s = k_dp_sharp_strength[l];
        memcpy(t, o, sizeof t);
        assert(!dp_sharp_table(t, 1, s));
        dp_taps_get(t, k); assert(k[0] == 256 + 2 * s && k[1] == -s && k[2] == -s && k[3] == 0);
        assert(!memcmp(t + 1024, o + 1024, 2048));                    /* chroma untouched */
        for (int i = 0; i < DP_LUT_BYTES; i += 16) for (int h = 0; h < 2; h++) { dp_taps_get(t + i + h * 5, k); assert(k[0] + k[1] + k[2] + k[3] == 256); }
    }
    t[0] ^= 1; assert(dp_sharp_table(t, 1, 0) == -1);                 /* unknown table is refused */
    puts("dp_sharp ok");
}
