/* A producer in real time (10 ms packets), one hole, a reader that gives up after 20 ms like the
 * shim. serve_pull must answer in time while it settles the debt. Runs on Linux and macOS:
 * cc -w -DSRC='"../src/audio/audiod_pull.c"' tests/audiod_block.c -lpthread -o /tmp/t && /tmp/t */
#ifndef SRC
#define SRC "../src/audio/audiod_pull.c"
#endif
#include <sys/types.h>
#include <sys/socket.h>
#ifdef __APPLE__
#define SOCK_CLOEXEC 0
#define SOCK_NONBLOCK 0
#define SYS_memfd_create 0
#define accept4(a, b, c, d) accept(a, b, c)
#endif
#define main daemon_main
#include SRC
#undef main
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
static int prod[2]; static volatile int stop;
static void *producer(void *x) { static uint8_t b[3840]; int64_t t = now_us();
    while (!stop) { write(prod[1], b, sizeof b); t += 10000; int64_t d = t - now_us(); if (d > 0) usleep(d); } return NULL; }
int main(void) {
    int pull[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, prod); socketpair(AF_UNIX, SOCK_STREAM, 0, pull);
    int big = 1 << 20; setsockopt(pull[0], SOL_SOCKET, SO_SNDBUF, &big, sizeof big); setsockopt(pull[1], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    pthread_t t; pthread_create(&t, NULL, producer, NULL);
    usleep(90000); ring_fill(prod[0]); int started = 1; long long under = 0; int late = 0; long worst = 0;
    skip_bytes = BPS * 60 / 1000;                       /* one lost 60 ms block */
    static uint8_t got[23040];
    for (int i = 0; i < 60; i++) {
        int64_t a = now_us(); assert(serve_pull(pull[0], 23040, 1, prod[0], &started, &under) == 0);
        long ms = (now_us() - a) / 1000; if (ms > worst) worst = ms; if (ms >= 20) late++;
        assert(recv(pull[1], got, sizeof got, MSG_WAITALL) == sizeof got);
        while (now_us() < a + 60000) {                  /* the main loop between two pulls */
            struct pollfd p = {.fd = prod[0], .events = POLLIN};
            if (ring_n < RING_HIGH && poll(&p, 1, 2) > 0) ring_fill(prod[0]); else usleep(1000);
        }
    }
    stop = 1; printf("answers later than 20 ms: %d of 60, slowest %ld ms, silence %lld ms\n", late, worst, under * 1000 / BPS);
    assert(late == 0 && under * 1000 / BPS <= 120); puts("PASS"); return 0; }
