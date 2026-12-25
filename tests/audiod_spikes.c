/* Wi-Fi that holds packets back for 30..90 ms now and then: the sound must stop breaking after the
 * first holes and the delay must stay bounded. Real ring_fill/serve_pull/trim_socket, virtual time.
 * cc -w -DSOCK_CLOEXEC=0 -DSYS_memfd_create=0 "-Daccept4(a,b,c,d)=accept(a,b,c)" -Isrc/audio tests/audiod_spikes.c -o /tmp/t && /tmp/t */
#undef NDEBUG
#include <assert.h>
#define main audiod_main
#include "audiod_pull.c"
#undef main
#define MS (BPS / 1000)
static long early, late, top;
static void run(int every, int lo, int hi, int ph) {
    int in[2], sink = open("/dev/null", O_WRONLY), started = 0, sent = 0, hold = 0; long long under = 0, at = 0;
    static uint8_t pkt[10 * MS]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, in)); int room = 256 * 1024;
    setsockopt(in[1], SOL_SOCKET, SO_SNDBUF, &room, sizeof room); setsockopt(in[0], SOL_SOCKET, SO_RCVBUF, &room, sizeof room);
    fcntl(in[0], F_SETFL, O_NONBLOCK); fcntl(in[1], F_SETFL, O_NONBLOCK);
    ring_clear(); skip_bytes = 0; lead_reset(1); lead_link(!every); srand(3); top = 0;
    for (int t = 0; t < 120000; t++) {
        if (every && t % every == every / 2) hold = t + lo + rand() % (hi - lo + 1);
        if (t >= hold) for (; sent * 10 <= t; sent++) (void)!write(in[1], pkt, sizeof pkt);
        while (ring_fill(in[0]) > 0) {}
        if (t % 250 == 0) trim_socket(in[0]);
        if (t > 100 && t % 60 == ph) assert(!serve_pull(sink, 60 * MS, 1, in[0], &started, &under));
        if (t == 30000) at = under;
        int q = 0; ioctl(in[0], FIONREAD, &q); if (t > 30000 && (long)((ring_n + q) / MS) > top) top = (ring_n + q) / MS;
    }
    early = at / MS; late = (under - at) / MS; close(in[0]); close(in[1]); close(sink);
}
int main(void) {
    int bad = 0; struct { int every, lo, hi, silence, delay; } c[] = {{0,0,0,0,100},{700,20,55,0,220},{1500,30,70,0,230},{4000,40,90,40,250}};
    for (int i = 0; i < 4; i++) { long e = 0, l = 0, m = 0;
        for (int ph = 3; ph < 60; ph += 14) { run(c[i].every, c[i].lo, c[i].hi, ph); if (early > e) e = early; if (late > l) l = late; if (top > m) m = top; }
        int f = e > (c[i].hi > 80 ? 20 : 0) || l > c[i].silence || m > c[i].delay; bad += f;
        fprintf(stderr, "spike %d-%d ms every %d: silence first 30 s %ld, next 90 s %ld ms, most queued before a pull %ld ms%s\n", c[i].lo, c[i].hi, c[i].every, e, l, m, f ? "  BAD" : ""); }
    fputs(bad ? "FAIL\n" : "PASS\n", stderr); return bad != 0;
}
