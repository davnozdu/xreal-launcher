/* mpoke <pa> <base.bin> <dx> <dy> : mesh points (x,y float) shifted, uncached via /dev/mem */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
int main(int c, char **v) {
    if (c < 5) return 2;
    unsigned long pa = strtoul(v[1], 0, 16);
    FILE *f = fopen(v[2], "rb"); if (!f) return 3;
    static float b[20480 / 4]; size_t n = fread(b, 4, 20480 / 4, f); fclose(f);
    float dx = atof(v[3]), dy = atof(v[4]);
    int fd = open("/dev/mem", O_RDWR | O_SYNC); if (fd < 0) return 4;
    volatile float *m = mmap(0, 20480 + 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, pa & ~0xffful);
    if (m == MAP_FAILED) return 5;
    m += (pa & 0xfff) / 4;
    int k = 0;
    for (size_t i = 0; i + 1 < n; i += 2) {
        if (b[i] > -5000 && b[i] < 5000 && b[i + 1] > -5000 && b[i + 1] < 5000 && (b[i] != 0 || b[i + 1] != 0)) { m[i] = b[i] + dx; m[i + 1] = b[i + 1] + dy; k++; }
    }
    printf("shifted %d points\n", k);
    return 0;
}
