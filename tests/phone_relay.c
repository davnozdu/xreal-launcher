/* A game's sound over the phone: the real daemon loop against a fake tunnel + phone.
 * cc -w tests/phone_relay.c -lpthread -o /tmp/t && /tmp/t */
#include <sys/types.h>
#include <sys/socket.h>
#ifdef __APPLE__
#define SOCK_CLOEXEC 0
#define SYS_memfd_create 0
#define accept4(a, b, c, d) accept(a, b, c)
#endif
#define XR_PHONE_FLAG "/tmp/xr-test-phone-flag"
#define XR_PHONE_SOCKS_PORT 21080
#define main daemon_main
#include "../src/audio/audiod_pull.c"
#undef main
#undef NDEBUG
#include <assert.h>
#include <netinet/in.h>
static volatile int status, hang_up, calls, frames, bad, asap = 1, live;
static volatile int next_value = 1;
static void *phone_side(void *x) {
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1; setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(21080), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(ls, (void *)&a, sizeof a) == 0 && listen(ls, 4) == 0);
    for (;;) {
        int c = accept(ls, 0, 0); uint8_t b[4096]; calls++;
        assert(!xr_phone_get(c, b, 3) && b[0] == 5); b[1] = 0; send(c, b, 2, 0);
        assert(!xr_phone_get(c, b, 10) && b[3] == 1 && b[4] == 127 && b[8] * 256 + b[9] == 8766);
        uint8_t ok[10] = {5, 0, 0, 1}; send(c, ok, 10, 0);
        assert(!xr_phone_get(c, b, 8) && !memcmp(b, "XRA1", 4));
        uint8_t st[4] = {status}; send(c, st, 4, 0);
        live = !status;
        while (!status && !hang_up) {
            uint8_t h[12]; struct pollfd p = {c, POLLIN}; if (poll(&p, 1, 20) <= 0) continue;
            if (xr_phone_get(c, h, 12)) break;
            uint32_t n; int32_t due; memcpy(&n, h + 4, 4); memcpy(&due, h + 8, 4); assert(n <= sizeof b);
            if (n && xr_phone_get(c, b, n)) break;
            if (h[0] != 1) continue;
            if (due != XR_PHONE_ASAP) asap = 0;
            int16_t *s = (void *)b;
            for (uint32_t i = 0; i < n / 4; i++, frames++) { if (s[2 * i] != (int16_t)next_value || s[2 * i + 1] != -s[2 * i]) bad++; next_value = next_value % 30000 + 1; }
        }
        live = 0; close(c);
    }
}
static void *daemon_thread(void *x) { char *v[] = {"audiod", 0}; daemon_main(1, v); return 0; }
static int producer(void) { int s = socket(AF_UNIX, SOCK_STREAM, 0); struct sockaddr_un_ a = {0};
#ifdef __APPLE__
    a.family = AF_UNIX << 8;
#else
    a.family = AF_UNIX;
#endif
    strcpy(a.path, SOCK_PATH); assert(connect(s, (void *)&a, sizeof a) == 0); return s; }
static int value = 1;
static void feed(int s, int ms) { for (int k = 0; k < ms / 10; k++) { int32_t b[960];
    for (int i = 0; i < 480; i++) { b[2 * i] = value << 16; b[2 * i + 1] = -value * 65536; value = value % 30000 + 1; }
    /* odd pieces: a block may end inside a frame */
    assert(write(s, b, 1001) == 1001); assert(write(s, (char *)b + 1001, sizeof b - 1001) == sizeof b - 1001); usleep(10000); } }
int main(void) {
    pthread_t t; unlink(XR_PHONE_FLAG); close(open(XR_PHONE_FLAG, O_CREAT | O_WRONLY, 0644));
    pthread_create(&t, 0, phone_side, 0); usleep(50000); pthread_create(&t, 0, daemon_thread, 0); usleep(200000);
    int s = producer(); for (int i = 0; i < 300 && !live; i++) usleep(10000); usleep(200000); assert(live);
    feed(s, 1000); usleep(100000);
    printf("frames %d bad %d asap %d\n", frames, bad, asap); assert(frames == 48000 && !bad && asap);
    hang_up = 1; feed(s, 200); assert(!live && phone_fd < 0);                 /* headphones off: glasses */
    int f = frames; status = 1; hang_up = 0; feed(s, 3500); assert(frames == f && calls >= 2);
    status = 0; feed(s, 3500); assert(live);                                  /* and on again: by itself */
    f = frames; feed(s, 500); assert(frames - f > 20000);
    unlink(XR_PHONE_FLAG); feed(s, 1000); assert(!live && phone_fd < 0);      /* switched back */
    close(s); usleep(200000); puts("ok"); return 0;
}
