/* regpoke <phys_hex> <val_hex> : write one 32-bit register via /dev/mem */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
int main(int c, char **v) {
    if (c < 3) return 2;
    unsigned long pa = strtoul(v[1], 0, 16); uint32_t val = strtoul(v[2], 0, 16);
    int fd = open("/dev/mem", O_RDWR | O_SYNC); if (fd < 0) return 3;
    volatile uint32_t *m = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, pa & ~0xffful);
    if (m == MAP_FAILED) return 4;
    volatile uint32_t *r = m + (pa & 0xfff) / 4;
    uint32_t old = *r; *r = val;
    printf("%lx: %08x -> %08x (now %08x)\n", pa, old, val, *r);
    return 0;
}
