/* Steam sound must not keep the start-up lead for ever, nor break when packets jitter.
 * Real ring_fill/serve_pull, virtual time: 10 ms packets in, 60 ms hardware pulls out.
 * cc -w -DSOCK_CLOEXEC=0 -DSYS_memfd_create=0 "-Daccept4(a,b,c,d)=accept(a,b,c)" -Isrc/audio tests/audiod_lead.c -o /tmp/t && /tmp/t */
#undef NDEBUG
#include <assert.h>
#define main audiod_main
#include "audiod_pull.c"
#undef main
#define MS (BPS / 1000)
static int step_max;
static long under_ms, lead_ms;
static void run(int steam, int jitter, int phase) {
    int in[2], out[2], started = 0, sent = 0; long long under = 0, at10 = 0; int32_t last = 0;
    static int32_t pkt[10 * MS / 4], got[60 * MS / 4]; static double ph;
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, in) && !socketpair(AF_UNIX, SOCK_STREAM, 0, out));
    int room = 256 * 1024;
    setsockopt(in[1], SOL_SOCKET, SO_SNDBUF, &room, sizeof room); setsockopt(in[0], SOL_SOCKET, SO_RCVBUF, &room, sizeof room);
    setsockopt(out[0], SOL_SOCKET, SO_SNDBUF, &room, sizeof room); setsockopt(out[1], SOL_SOCKET, SO_RCVBUF, &room, sizeof room);
    fcntl(in[0], F_SETFL, O_NONBLOCK); fcntl(in[1], F_SETFL, O_NONBLOCK);
    ring_clear(); skip_bytes = 0; step_max = 0; lead_reset(steam); if (steam) lead_link(1); srand(7); ph = 0;
    size_t least = RING_BYTES; int due = 0;
    for (int t = 0; t < 60000; t++) {
        while (sent * 10 + due <= t) {        /* packet k arrives at 10k + 0..jitter ms */
            for (int i = 0; i < 10 * MS / 4; i += 2) { pkt[i] = pkt[i + 1] = (int32_t)(5e8 * __builtin_sin(ph)); ph += 6.2831853 * 200 / RATE; }
            (void)!write(in[1], pkt, sizeof pkt); sent++; due = jitter ? rand() % jitter : 0;
        }
        while (ring_fill(in[0]) > 0) {}
        if (t > 100 && t % 60 == phase) {
            assert(!serve_pull(out[0], 60 * MS, 1, in[0], &started, &under));
            assert(read(out[1], got, sizeof got) == sizeof got);
            if (t == 10000 / 60 * 60 + phase) at10 = under;
            if (t > 1000 && under == 0) for (int i = 0; i < 60 * MS / 4; i += 2) { int d = abs(got[i] / 1000 - last / 1000); if (d > step_max) step_max = d; last = got[i]; } else last = got[60 * MS / 4 - 2];
            if (t > 30000 && ring_n < least) least = ring_n;
        }
    }
    under_ms = (long)((under - at10) / MS); lead_ms = (long)(least / MS);
    for (int i = 0; i < 2; i++) { close(in[i]); close(out[i]); }
}
int main(void) {
    int bad = 0;
    for (int ph = 3; ph < 60; ph += 14) for (int j = 0; j <= 30; j += 10) {
        run(1, j, ph); int fail = lead_ms > 25 || under_ms > 0 || step_max > 40000;   /* 200 Hz tone: 13090 per sample */
        bad += fail; if (fail) printf("steam jitter %d phase %d: lead %ld ms, silence %ld ms, step %d\n", j, ph, lead_ms, under_ms, step_max);
        run(0, j, ph); printf("film %d %d lead %ld silence %ld step %d\n", j, ph, lead_ms, under_ms, step_max);
    }
    puts(bad ? "FAIL" : "PASS"); return bad != 0;
}
