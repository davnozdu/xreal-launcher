/* wpoke <pa> <base.bin> <dx> <dy> : write warp table (H' = T*H) uncached via /dev/mem */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
int main(int c, char **v) {
    if (c < 5) return 2;
    unsigned long pa = strtoul(v[1], 0, 16);
    FILE *f = fopen(v[2], "rb"); if (!f) return 3;
    static float b[86016 / 4]; size_t n = fread(b, 4, 86016 / 4, f); fclose(f);
    double dx = atof(v[3]), dy = atof(v[4]);
    int fd = open("/dev/mem", O_RDWR | O_SYNC); if (fd < 0) { perror("mem"); return 4; }
    volatile float *m = mmap(0, 86016 + 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, pa & ~0xffful);
    if (m == MAP_FAILED) { perror("mmap"); return 5; }
    m += (pa & 0xfff) / 4;
    printf("before m02 %g ", m[2]);
    for (int k = 0; k < 35 * 61; k++) {
        const float *h = b + k * 9; float o[9];
        for (int j = 0; j < 3; j++) { o[j] = h[j] + dx * h[6 + j]; o[3 + j] = h[3 + j] + dy * h[6 + j]; o[6 + j] = h[6 + j]; }
        for (int j = 0; j < 9; j++) m[k * 9 + j] = o[j];
    }
    printf("after m02 %g (n %zu)\n", m[2], n);
    return 0;
}
