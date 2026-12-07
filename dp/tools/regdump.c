/* regdump <out> : read-only snapshot of the register blocks Flinger maps
 * (/dev/mem 0x08800000 + 0x20000/0x30000/0x40000/0x50000, first 4 KB each) */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
#include <setjmp.h>
#include <signal.h>
static sigjmp_buf jb;
static void on_bus(int sig) { (void)sig; siglongjmp(jb, 1); }
int main(int c, char **v) {
    if (c < 2) return 2;
    int fd = open("/dev/mem", O_RDONLY | O_SYNC);
    if (fd < 0) { perror("open"); return 3; }
    volatile uint32_t *m = mmap(0, 0x100000, PROT_READ, MAP_SHARED, fd, 0x08800000);
    if (m == MAP_FAILED) { perror("mmap"); return 4; }
    signal(SIGBUS, on_bus);
    signal(SIGSEGV, on_bus);
    FILE *o = fopen(v[1], "wb");
    int bad = 0;
    const uint32_t blk[4] = {0x20000, 0x30000, 0x40000, 0x50000};
    for (int b = 0; b < 4; b++)
        for (uint32_t off = 0; off < 0x1000; off += 4) {
            volatile uint32_t val = 0xdeadbeef;
            if (!sigsetjmp(jb, 1)) val = m[(blk[b] + off) / 4]; else { bad++; signal(SIGBUS, on_bus); }
            uint32_t w = val; fwrite(&w, 4, 1, o);
        }
    fclose(o);
    printf("ok, %d unreadable\n", bad);
    return 0;
}
