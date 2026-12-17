/* pacedpcm - feed the audiod producer socket like a real player does.
 *
 * Writes 100 ms of silence every 100 ms (audio clock), and after --burst-ms injects one
 * huge burst, the way a player does when its video clock jumps after a stall. Used to check
 * that xreal_audiod trims the socket queue instead of letting the sound stay late.
 *
 * proxq-style raw socket, no libs:  s32le stereo 48 kHz.
 *
 * Usage: pacedpcm [seconds] [burst_mb]
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <sys/un.h>

#define SOCK_PATH "/tmp/xreal-audiod.sock"
#define BPS (48000 * 8)

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
}

int main(int argc, char **argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 30;
    int burst_mb = argc > 2 ? atoi(argv[2]) : 2;
    static uint8_t chunk[BPS / 10];
    static uint8_t big[1 << 20];

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", SOCK_PATH);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        perror("connect");
        return 1;
    }
    printf("pacedpcm: connected, %d s, burst %d MB at 10 s\n", secs, burst_mb);
    fflush(stdout);

    int64_t t0 = now_us(), next = t0;
    long long written = 0;
    int burst_done = 0;
    while (now_us() - t0 < (int64_t)secs * 1000000) {
        if (!burst_done && now_us() - t0 >= 10000000 && burst_mb > 0) {
            burst_done = 1;
            for (int i = 0; i < burst_mb * 1024; i++) {
                if (write_all(fd, big, sizeof(big)) != 0) { perror("burst write"); return 1; }
                written += sizeof(big);
            }
            printf("pacedpcm: burst of %d MB written\n", burst_mb);
            fflush(stdout);
        }
        if (write_all(fd, chunk, sizeof(chunk)) != 0) { perror("write"); return 1; }
        written += sizeof(chunk);
        next += 100000;
        int64_t wait = next - now_us();
        if (wait > 0) usleep((useconds_t)wait);
        else next = now_us();
    }
    printf("pacedpcm: done, %lld bytes = %lld ms of audio\n", written, written * 1000 / BPS);
    fflush(stdout);
    close(fd);
    return 0;
}
