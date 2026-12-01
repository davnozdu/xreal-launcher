/* xreal_audiod - one continuous audio stream to the glasses speakers.
 *
 * The firmware only plays WAV files (NRAudioPlayWavFile -> audio_service), which made every
 * player cut audio into clips (audible joints every few seconds, no clean seeking). With
 * xreal_audio_shim.so preloaded into audio_service, a WAV file that is still being written
 * plays as a stream: audio_service waits at the end of the file instead of stopping.
 *
 * This daemon owns that endless file (/tmp/xreal-live-N.wav, 48 kHz stereo s32le), keeps it
 * LEAD_MS ahead of the playback position in real time, and fills it from whichever producer
 * is connected to the UNIX socket /tmp/xreal-audiod.sock (raw s32le stereo 48 kHz PCM).
 * No producer -> silence; idle for IDLE_S -> the daemon stops writing (the shim then hands
 * audio_service silence without blocking it) and resumes on the next producer. A new connection drops what is still buffered,
 * so a player seeks by reconnecting. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define SOCK_PATH "/tmp/xreal-audiod.sock"
#define RATE 48000
#define FRAME 8                       /* stereo s32le */
#define BPS (RATE * FRAME)            /* 384000 bytes per second */
#define LEAD_MS 100
#define RING_BYTES (BPS * 2)
#define RING_HIGH (BPS * 3 / 10)      /* stop reading the producer above 300 ms buffered */
#define DECLARED 0x7FFF0000u          /* data bytes per stream file: ~93 min */
#define IDLE_S 20

struct sockaddr_un_ { unsigned short family; char path[108]; };

static uint8_t ring[RING_BYTES];
static size_t ring_r, ring_n;
static int (*play_wav)(const char *);

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void say(const char *msg, long a, long b) {
    printf("[audiod] %s %ld %ld\n", msg, a, b);
    fflush(stdout);
}

static void put_le(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

struct stream {
    int fd, index, active;
    uint32_t written;                 /* data bytes written */
    int64_t t0;                       /* clock time of data byte 0 */
    char path[48];
};

static int write_all(int fd, const uint8_t *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
}

static int stream_start(struct stream *s, int index) {
    uint8_t h[44];
    memcpy(h, "RIFF", 4); put_le(h + 4, DECLARED + 36); memcpy(h + 8, "WAVEfmt ", 8);
    put_le(h + 16, 16); h[20] = 1; h[21] = 0; h[22] = 2; h[23] = 0;     /* PCM, stereo */
    put_le(h + 24, RATE); put_le(h + 28, BPS); h[32] = FRAME; h[33] = 0; h[34] = 32; h[35] = 0;
    memcpy(h + 36, "data", 4); put_le(h + 40, DECLARED);
    snprintf(s->path, sizeof(s->path), "/tmp/xreal-live-%d.wav", index);
    unlink(s->path);
    s->fd = open(s->path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (s->fd < 0 || write_all(s->fd, h, sizeof(h)) != 0) return -1;
    static uint8_t silence[BPS / 5];              /* 200 ms head start of silence */
    if (write_all(s->fd, silence, sizeof(silence)) != 0) return -1;
    s->written = sizeof(silence);
    s->t0 = now_us() + 50000;                     /* playback starts shortly after the request */
    s->index = index;
    s->active = 1;
    int rc = play_wav(s->path);
    say("stream started", index, rc);
    return 0;
}

/* finish a stream file: the rest of its declared length as silence, then close */
static void stream_finish(struct stream *s) {
    static uint8_t zeros[65536];
    while (s->written < DECLARED) {
        uint32_t n = DECLARED - s->written;
        if (n > sizeof(zeros)) n = sizeof(zeros);
        if (write_all(s->fd, zeros, n) != 0) break;
        s->written += n;
    }
    close(s->fd);
    s->active = 0;
}

static size_t ring_take(uint8_t *out, size_t n) {
    size_t got = 0;
    while (got < n && ring_n) {
        size_t chunk = RING_BYTES - ring_r;
        if (chunk > ring_n) chunk = ring_n;
        if (chunk > n - got) chunk = n - got;
        memcpy(out + got, ring + ring_r, chunk);
        ring_r = (ring_r + chunk) % RING_BYTES;
        ring_n -= chunk;
        got += chunk;
    }
    return got;
}

static int ring_fill(int fd) {
    size_t space = RING_BYTES - ring_n;
    if (!space) return 0;
    size_t w = (ring_r + ring_n) % RING_BYTES;
    size_t chunk = RING_BYTES - w;
    if (chunk > space) chunk = space;
    ssize_t n = read(fd, ring + w, chunk);
    if (n > 0) ring_n += (size_t)n;
    return (int)n;
}

/* xreal_audiod --send <file|->: stream raw s32le stereo 48 kHz PCM into the daemon */
static int send_main(const char *src) {
    int in = strcmp(src, "-") ? open(src, O_RDONLY) : 0;
    int s = socket(1, SOCK_STREAM, 0);
    struct sockaddr_un_ addr = {.family = 1};
    snprintf(addr.path, sizeof(addr.path), "%s", SOCK_PATH);
    if (in < 0 || s < 0 || connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        say("send: cannot connect", errno, 0);
        return 1;
    }
    static uint8_t buf[65536];
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n <= 0) break;
        if (write_all(s, buf, (size_t)n) != 0) break;
    }
    close(s);
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 2 && !strcmp(argv[1], "--send")) return send_main(argv[2]);
    if (!dlopen("libstdc++.so.6", RTLD_NOW | RTLD_GLOBAL)) { say("no libstdc++", 0, 0); return 1; }
    void *lib = dlopen("/lib/libaudio.so", RTLD_NOW | RTLD_GLOBAL);
    play_wav = lib ? (int (*)(const char *))dlsym(lib, "NRAudioPlayWavFile") : NULL;
    if (!play_wav) { say("no NRAudioPlayWavFile", 0, 0); return 1; }

    int ls = socket(1 /* AF_UNIX */, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un_ addr = {.family = 1};
    snprintf(addr.path, sizeof(addr.path), "%s", SOCK_PATH);
    unlink(SOCK_PATH);
    if (ls < 0 || bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(ls, 2) != 0) {
        say("socket failed", errno, 0);
        return 1;
    }
    say("listening", 0, 0);

    struct stream cur = {.fd = -1};
    int client = -1, paused = 1, next_index = 0;
    int64_t last_audio = 0;
    static uint8_t out[BPS / 10];

    for (;;) {
        struct pollfd p[2] = {{.fd = ls, .events = POLLIN}, {.fd = client, .events = 0}};
        if (client >= 0 && ring_n < RING_HIGH) p[1].events = POLLIN;
        poll(p, client >= 0 ? 2 : 1, 4);
        int64_t now = now_us();

        if (p[0].revents & POLLIN) {
            int c = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
            if (c >= 0) {
                if (client >= 0) close(client);
                client = c;
                ring_r = ring_n = 0;           /* a new producer (or a seek) starts fresh */
                last_audio = now;
                say("producer connected", c, 0);
                if (!cur.active) {
                    if (stream_start(&cur, next_index++) != 0) { say("stream start failed", errno, 0); return 1; }
                } else if (paused) {
                    /* resume: playback continues from what was written; restart the clock there */
                    cur.t0 = now - (int64_t)cur.written * 1000000 / BPS + LEAD_MS * 1000;
                }
                paused = 0;
            }
        }
        if (client >= 0 && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            int n = ring_fill(client);
            if (n > 0) last_audio = now;
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                close(client);
                client = -1;
                say("producer gone", (long)ring_n, 0);
            }
        }
        if (cur.active && paused && now - cur.t0 > (int64_t)(DECLARED / BPS - 30) * 1000000) {
            /* idle for ~90 min: audio_service reaches the declared end by itself; start over next time */
            close(cur.fd);
            cur.active = 0;
            unlink(cur.path);
            say("idle stream retired", cur.index, 0);
        }
        if (!cur.active || paused) continue;

        /* keep the file LEAD_MS ahead of the playback position */
        int64_t target = (now - cur.t0 + LEAD_MS * 1000) * BPS / 1000000;
        target &= ~(int64_t)(FRAME - 1);
        while ((int64_t)cur.written < target) {
            size_t n = (size_t)(target - cur.written);
            if (n > sizeof(out)) n = sizeof(out);
            size_t got = ring_take(out, n);
            if (got < n) memset(out + got, 0, n - got);   /* underrun / no producer: silence */
            if (write_all(cur.fd, out, n) != 0) { say("write failed", errno, 0); break; }
            cur.written += (uint32_t)n;
        }

        if (client < 0 && ring_n == 0 && now - last_audio > (int64_t)IDLE_S * 1000000) {
            paused = 1;                       /* audio_service now waits at the end of the file */
            say("idle, paused at", (long)(cur.written / BPS), 0);
        }
        if (cur.written > DECLARED - (uint32_t)BPS * 10 ||
            now - cur.t0 > (int64_t)(DECLARED / BPS - 10) * 1000000) {   /* idle silence counts too */
            say("stream full, switching", cur.index, 0);
            stream_finish(&cur);
            char old[48];
            snprintf(old, sizeof(old), "/tmp/xreal-live-%d.wav", cur.index - 1);
            unlink(old);
            if (stream_start(&cur, next_index++) != 0) return 1;
        }
    }
}
