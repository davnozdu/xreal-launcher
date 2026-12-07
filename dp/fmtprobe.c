/* fmtprobe [secs] [fmt...]: show an RGB565 test frame through dpgdc's app-frame path with
 * GDC format codes; frame: red | green | blue bars, white bottom strip, (index+1) white
 * squares top-left.  Frees everything on exit. */
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "xreal_frame.h"
#define W 1920
#define H 1080
static volatile int stop;
static void on_sig(int s) { (void)s; stop = 1; }
int main(int c, char **v) {
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
    int secs = c > 1 ? atoi(v[1]) : 5;
    int fmts[32], nf = 0;
    for (int i = 2; i < c && nf < 32; i++) fmts[nf++] = atoi(v[i]);
    if (!nf) for (int i = 0; i < 16; i++) if (i != 2) fmts[nf++] = i;
    void *ds = dlopen("/lib/libdisplayservice.so", RTLD_NOW | RTLD_GLOBAL);
    void *ms = dlopen("/usr/lib/libmpi_sys.so", RTLD_NOW | RTLD_GLOBAL);
    int (*init)(void) = dlsym(ds, "AR_MPI_SYS_Init");
    int (*alloc)(uint64_t *, void **, const char *, const char *, uint32_t) = dlsym(ms, "AR_MPI_SYS_MmzAlloc_Cached");
    int (*mfree)(uint64_t, void *) = dlsym(ms, "AR_MPI_SYS_MmzFree");
    int (*flush)(uint64_t, void *, uint32_t) = dlsym(ms, "AR_MPI_SYS_MmzFlushCache");
    if (!init || !alloc || !mfree || !flush || init()) { printf("api\n"); return 1; }
    const uint32_t bytes = W * H * 4;
    uint64_t pa; void *va;
    if (alloc(&pa, &va, "FmtProbe", NULL, bytes) || !va) { printf("alloc\n"); return 1; }
    int fd = open(XREAL_FRAME_SHM, O_RDWR | O_CREAT, 0644);
    if (fd < 0 || ftruncate(fd, 4096)) { mfree(pa, va); return 1; }
    struct xreal_frame_shm *f = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    for (int k = 0; k < nf && !stop; k++) {
        uint16_t *px = va;
        memset(va, 0, bytes);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                uint16_t col = x < W / 3 ? 0xf800 : x < 2 * W / 3 ? 0x07e0 : 0x001f;
                if (y > H * 3 / 4) col = 0xffff;
                px[y * W + x] = col;
            }
        for (int n = 0; n <= k; n++)
            for (int y = 60; y < 120; y++)
                for (int x = 60 + n * 90; x < 120 + n * 90; x++) px[y * W + x] = 0xffff;
        flush(pa, va, bytes);
        f->seq++;
        __sync_synchronize();
        f->magic = XREAL_FRAME_MAGIC; f->pid = getpid(); f->w = W; f->h = H;
        f->stride_y = W * 2; f->stride_c = W; f->pa_y = (uint32_t)pa; f->pa_u = (uint32_t)pa; f->pa_v = (uint32_t)pa;
        f->fmt = (uint32_t)fmts[k]; f->frame++; f->active = 1;
        __sync_synchronize();
        f->seq++;
        printf("step %d (squares %d): fmt %d\n", k + 1, k + 1, fmts[k]);
        for (int t = 0; t < secs * 10 && !stop; t++) usleep(100000);
    }
    f->seq++; __sync_synchronize(); f->active = 0; f->fmt = 0; __sync_synchronize(); f->seq++;
    usleep(100000);
    munmap(f, 4096);
    mfree(pa, va);
    printf("done\n");
    return 0;
}
