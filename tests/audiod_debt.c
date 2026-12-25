/* One Wi-Fi stall must not break the sound for good. Real ring_fill/serve_pull, virtual time:
 * 10 ms packets in, 60 ms hardware pulls out.
 * cc -w -DSOCK_CLOEXEC=0 -DSYS_memfd_create=0 "-Daccept4(a,b,c,d)=accept(a,b,c)" -Isrc/audio tests/audiod_debt.c -o /tmp/t && /tmp/t */
#undef NDEBUG
#include <assert.h>
#define main audiod_main
#include "audiod_pull.c"
#undef main
#define MS (BPS / 1000)
static long late_ms, end_delay_ms;
/* lose: packets of the stall never arrive; otherwise they come together after it */
static void run(int stall, int lose, int phase) {
    int in[2], sink = open("/dev/null", O_WRONLY), started = 0, held = 0;
    long long under = 0, before = 0;
    static uint8_t pkt[10 * MS];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, in));
    int room = 256 * 1024; setsockopt(in[1], SOL_SOCKET, SO_SNDBUF, &room, sizeof room); setsockopt(in[0], SOL_SOCKET, SO_RCVBUF, &room, sizeof room);
    fcntl(in[0], F_SETFL, O_NONBLOCK); fcntl(in[1], F_SETFL, O_NONBLOCK);
    ring_clear(); skip_bytes = 0;
    for (int t = 0; t < 30000; t++) {
        int stalled = t >= 5000 && t < 5000 + stall;
        if (t % 10 == 0) {
            if (stalled) held++;
            else {
                if (!lose) for (; held; held--) (void)!write(in[1], pkt, sizeof pkt);
                held = 0;
                (void)!write(in[1], pkt, sizeof pkt);
            }
            while (ring_fill(in[0]) > 0) {}
        }
        if (t % 250 == 0) trim_socket(in[0]);   /* as the main loop does */
        if (t == 7000) before = under;      /* 2 s after the stall it must be over */
        if (t > 60 && t % 60 == phase) assert(!serve_pull(sink, 60 * MS, 1, in[0], &started, &under));
    }
    int pending = 0; ioctl(in[0], FIONREAD, &pending);
    late_ms = (long)((under - before) / MS); end_delay_ms = (long)((ring_n + pending) / MS);
    close(in[0]); close(in[1]); close(sink);
}
int main(void) {
    int bad = 0;
    for (int lose = 0; lose < 2; lose++) for (int stall = 60; stall <= 270; stall += 70) for (int ph = 3; ph < 60; ph += 14) {
        run(stall, lose, ph);
        int fail = late_ms > 0 || end_delay_ms > 200;
        if (fail && bad++ < 6) printf("stall %d ms %s: %ld ms of silence in the 23 s after it, delay %ld ms\n", stall, lose ? "lost" : "late", late_ms, end_delay_ms);
    }
    printf("%s (%d of 40 cases bad)\n", bad ? "FAIL" : "PASS", bad);
    return bad != 0;
}
