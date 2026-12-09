/* xreal_audiod - PCM mixer for the glasses speakers, pulled by audio_service, no files.
 *
 * The firmware has no ALSA playback device: the only card is the UAC1 gadget, and sound
 * reaches the speakers through libaudio.so, whose playback API is a WAV *path*. That
 * forced an endless tmpfs file with a declared size, punch-holes and a skip file to keep
 * a reader in step with the writers.
 *
 * Now the direction is reversed: xreal_audio_shim.so (preloaded into audio_service) opens
 * a path that does not exist, and every read() it makes asks *this* daemon for exactly the
 * bytes audio_service wants (request: u32 little-endian length; answer: that many bytes of
 * s32le stereo 48 kHz PCM). The reader pulls, so there is no pacing to drift, no file and
 * no cleanup of played pages: nothing is stored anywhere.
 *
 * Producers keep the old interface:
 *   /tmp/xreal-audiod.sock      one player, raw s32le stereo 48 kHz PCM (a reconnect seeks)
 *   /tmp/xreal-audiod-mix.sock  up to MAX_MIX short channels (UI sounds, TTS), summed in
 *   /tmp/xreal-audiod.pull.sock the shim asks for PCM, silence when there is none
 *
 * No producer -> silence. audio_service never waits longer than its own read loop.
 */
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
#define MIX_SOCK_PATH "/tmp/xreal-audiod-mix.sock"
#define PULL_PATH "/tmp/xreal-audiod.pull.sock"

#define MAX_MIX 4
#define MAX_PULL 2
#define RATE 48000
#define FRAME 8                     /* stereo s32le */
#define BPS (RATE * FRAME)          /* 384000 bytes per second */
#define RING_BYTES (BPS * 2)        /* 2 s cache for the player stream */
#define RING_HIGH (BPS * 1)         /* the ring *is* the lead now: read up to 1 s ahead */
#define MIX_RING_HIGH (BPS * 3 / 2) /* each mix channel may run 1.5 s ahead */
#define MAX_REQ 65536
/* The vendor player in audio_service only starts reading when libaudio is told to play a
 * path (NRAudioPlayWavFile -> audio2cmd IPC). The path itself need not exist: the shim
 * intercepts the open. One call covers DECLARED (~93 min); after that, or whenever
 * audio_service stops asking for data, we ask again with the next index. */
#define DECLARED 0x7FFF0000u
/* The player writes ~460 ms ahead of the video clock and expects the pipeline to hold
 * that much: keep the ring at the same level so A/V sync stays exactly as it was with
 * the old file lead. Until the ring is that full the reader gets silence. */
#define PREFILL_MS 400
#define PREFILL_BYTES (BPS * PREFILL_MS / 1000)

struct sockaddr_un_ { unsigned short family; char path[108]; };

static uint8_t ring[RING_BYTES];
static size_t ring_r, ring_n;

struct mix_chan {
    int fd;
    uint8_t *buf;
    size_t r, n;
};
static struct mix_chan mix_chans[MAX_MIX];

static void mix_init(void) {
    for (int i = 0; i < MAX_MIX; i++) {
        mix_chans[i].fd = -1;
        mix_chans[i].buf = NULL;
        mix_chans[i].r = mix_chans[i].n = 0;
    }
}

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void say(const char *msg, long a, long b) {
    printf("[audiod] %s %ld %ld\n", msg, a, b);
    fflush(stdout);
}

static int write_all(int fd, const uint8_t *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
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
    if (!space) { errno = EAGAIN; return -1; }   /* full is not the end of the stream */
    size_t w = (ring_r + ring_n) % RING_BYTES;
    size_t chunk = RING_BYTES - w;
    if (chunk > space) chunk = space;
    ssize_t n = read(fd, ring + w, chunk);
    if (n > 0) ring_n += (size_t)n;
    return (int)n;
}

static size_t chan_take(struct mix_chan *ch, uint8_t *out, size_t n) {
    size_t got = 0;
    if (!ch->buf) return 0;
    while (got < n && ch->n) {
        size_t chunk = RING_BYTES - ch->r;
        if (chunk > ch->n) chunk = ch->n;
        if (chunk > n - got) chunk = n - got;
        memcpy(out + got, ch->buf + ch->r, chunk);
        ch->r = (ch->r + chunk) % RING_BYTES;
        ch->n -= chunk;
        got += chunk;
    }
    if (ch->fd < 0 && ch->n == 0) {
        free(ch->buf);
        ch->buf = NULL;
        ch->r = 0;
    }
    return got;
}

static int chan_fill(struct mix_chan *ch) {
    if (!ch->buf || ch->fd < 0) return -1;
    size_t space = RING_BYTES - ch->n;
    if (!space) { errno = EAGAIN; return -1; }
    size_t w = (ch->r + ch->n) % RING_BYTES;
    size_t chunk = RING_BYTES - w;
    if (chunk > space) chunk = space;
    ssize_t n = read(ch->fd, ch->buf + w, chunk);
    if (n > 0) ch->n += (size_t)n;
    return (int)n;
}

static void mix_add_s32(uint8_t *dst, const uint8_t *src, size_t bytes) {
    size_t samples = bytes / 4;
    int32_t *d = (int32_t *)dst;
    const int32_t *s = (const int32_t *)src;
    for (size_t i = 0; i < samples; i++) {
        int64_t sum = (int64_t)d[i] + (int64_t)s[i];
        if (sum > INT32_MAX) sum = INT32_MAX;
        else if (sum < INT32_MIN) sum = INT32_MIN;
        d[i] = (int32_t)sum;
    }
}

static int (*play_wav)(const char *);
static int stream_idx;
static long long served;
static int64_t last_pull;

static void put_le(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

/* libaudio checks the path before it sends the play command (in *this* process, where the
 * shim is not loaded), so the name has to exist. It holds nothing but a WAV header that
 * declares ~93 min of PCM: no audio byte is ever written here, audio_service's shim serves
 * every read from memory. */
static void write_header(const char *path) {
    uint8_t h[44];
    memcpy(h, "RIFF", 4); put_le(h + 4, DECLARED + 36); memcpy(h + 8, "WAVEfmt ", 8);
    put_le(h + 16, 16); h[20] = 1; h[21] = 0; h[22] = 2; h[23] = 0;      /* PCM, stereo */
    put_le(h + 24, RATE); put_le(h + 28, BPS); h[32] = FRAME; h[33] = 0; h[34] = 32; h[35] = 0;
    memcpy(h + 36, "data", 4); put_le(h + 40, DECLARED);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    write_all(fd, h, sizeof(h));
    /* the reader stops when its position reaches the file size (it plays by size, not by
     * EOF of our hook), so the stub is stretched to the declared length. On tmpfs this is
     * sparse: no page is allocated until something is written, and nothing ever is. */
    ftruncate(fd, (off_t)(DECLARED + 44));
    close(fd);
}

/* tell audio_service (through libaudio's IPC) to start reading /tmp/xreal-live-<n>.wav;
 * the file is a header only, the shim answers every read */
static int start_stream(void) {
    if (!play_wav) return -1;
    char path[64];
    snprintf(path, sizeof(path), "/tmp/xreal-live-%d.wav", stream_idx++);
    write_header(path);
    int rc = play_wav(path);
    say("play_wav index rc", stream_idx - 1, rc);
    served = 0;
    return rc;
}

static int listen_unix(const char *path, int backlog) {
    int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un_ addr = {.family = AF_UNIX};
    snprintf(addr.path, sizeof(addr.path), "%s", path);
    unlink(path);
    if (ls < 0 || bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(ls, backlog) != 0) {
        if (ls >= 0) close(ls);
        return -1;
    }
    return ls;
}

/* xreal_audiod --send|--mix <file|->: pipe raw s32le stereo 48 kHz PCM into the daemon */
static int send_main(const char *src, const char *sock_path) {
    int in = strcmp(src, "-") ? open(src, O_RDONLY) : 0;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un_ addr = {.family = AF_UNIX};
    snprintf(addr.path, sizeof(addr.path), "%s", sock_path);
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

/* one request from the shim: exactly that many bytes, silence where there is no audio -
 * audio_service must always receive a full read. The player's stream is held back until
 * PREFILL_BYTES is buffered, which is the lead the old file-based design kept in front of
 * the reader; UI/mix channels play regardless. */
/* audio_service reads as fast as we answer, so the daemon has to be the clock: with the
 * growing file the reader was paced by the bytes that existed. A leaky bucket at
 * 48 kHz*8 B lets it read in real time with a 250 ms burst. */
static void pace(long long bytes) {
    static int64_t last;
    static long long tokens;
    const long long cap = (long long)BPS / 4;
    int64_t now = now_us();
    if (!last) last = now;
    while (bytes > 0) {
        tokens += (now - last) * (long long)BPS / 1000000;
        last = now;
        if (tokens > cap) tokens = cap;
        long long n = bytes < cap ? bytes : cap;
        if (tokens >= n) { tokens -= n; bytes -= n; continue; }
        usleep(2000);
        now = now_us();
    }
}

static int serve_pull(int fd, size_t count, int producer, int *started, long long *underrun) {
    static uint8_t out[MAX_REQ];
    static uint8_t mix_tmp[MAX_REQ];
    { static int64_t last; if (now_us() - last > 2000000) { last = now_us(); say("serve req bytes", (long)count, 0); } }

    size_t left = count;
    while (left) {
        size_t n = left < sizeof(out) ? left : sizeof(out);
        pace((long long)n);
        size_t got = 0;
        if (*started || ring_n >= PREFILL_BYTES) {
            *started = 1;
            got = ring_take(out, n);
        }
        if (got < n) {
            memset(out + got, 0, n - got);
            if (producer && *started) *underrun += (long long)(n - got);
        }
        for (int i = 0; i < MAX_MIX; i++) {
            if (!mix_chans[i].buf || mix_chans[i].n == 0) continue;
            size_t mg = chan_take(&mix_chans[i], mix_tmp, n);
            if (mg > 0) mix_add_s32(out, mix_tmp, mg & ~(size_t)3);
        }
        if (write_all(fd, out, n) != 0) return -1;
        served += (long long)n;
        last_pull = now_us();
        left -= n;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 2 && !strcmp(argv[1], "--send")) return send_main(argv[2], SOCK_PATH);
    if (argc > 2 && !strcmp(argv[1], "--mix")) return send_main(argv[2], MIX_SOCK_PATH);

    mix_init();
    int ls_push = listen_unix(SOCK_PATH, 2);
    int ls_mix = listen_unix(MIX_SOCK_PATH, MAX_MIX);
    int ls_pull = listen_unix(PULL_PATH, MAX_PULL);
    if (ls_push < 0 || ls_mix < 0 || ls_pull < 0) {
        say("socket failed", errno, 0);
        return 1;
    }
    say("listening (pull), rate", RATE, MAX_PULL);

    if (!dlopen("libstdc++.so.6", RTLD_LAZY | RTLD_GLOBAL)) {
        const char *e = dlerror();
        say("no libstdc++", 0, 0);
        if (e) { printf("[audiod] %s\n", e); fflush(stdout); }
    }
    void *lib = dlopen("/lib/libaudio.so", RTLD_LAZY | RTLD_GLOBAL);
    play_wav = lib ? (int (*)(const char *))dlsym(lib, "NRAudioPlayWavFile") : NULL;
    if (!play_wav) {
        const char *e = lib ? dlerror() : "libaudio did not load";
        say("no NRAudioPlayWavFile", 0, 0);
        if (e) { printf("[audiod] %s\n", e); fflush(stdout); }
    }
    last_pull = now_us();
    start_stream();

    int client = -1;
    int pulls[MAX_PULL];
    int req_have[MAX_PULL];
    uint32_t req[MAX_PULL];
    for (int i = 0; i < MAX_PULL; i++) { pulls[i] = -1; req_have[i] = 0; }
    long long underrun_bytes = 0;
    int started = 0;
    int64_t underrun_report = now_us() + 5000000;

    for (;;) {
        struct pollfd p[3 + 1 + MAX_MIX + MAX_PULL];
        int nfds = 0;
        int i_push, i_mix, i_pull, i_cli = -1;
        int i_ch[MAX_MIX], i_pc[MAX_PULL];
        p[nfds] = (struct pollfd){.fd = ls_push, .events = POLLIN}; i_push = nfds++;
        p[nfds] = (struct pollfd){.fd = ls_mix, .events = POLLIN};  i_mix = nfds++;
        p[nfds] = (struct pollfd){.fd = ls_pull, .events = POLLIN}; i_pull = nfds++;
        if (client >= 0) {
            p[nfds] = (struct pollfd){.fd = client, .events = ring_n < RING_HIGH ? POLLIN : 0};
            i_cli = nfds++;
        }
        for (int i = 0; i < MAX_MIX; i++) {
            i_ch[i] = -1;
            if (mix_chans[i].fd >= 0) {
                p[nfds] = (struct pollfd){.fd = mix_chans[i].fd,
                                          .events = mix_chans[i].n < MIX_RING_HIGH ? POLLIN : 0};
                i_ch[i] = nfds++;
            }
        }
        for (int i = 0; i < MAX_PULL; i++) {
            i_pc[i] = -1;
            if (pulls[i] >= 0) {
                p[nfds] = (struct pollfd){.fd = pulls[i], .events = POLLIN};
                i_pc[i] = nfds++;
            }
        }
        /* idle: block until somebody needs audio (0 wakeups/s); with a producer attached
         * wake up once a second to keep audio_service reading */
        poll(p, (nfds_t)nfds, client >= 0 ? 1000 : -1);

        if (p[i_push].revents & POLLIN) {
            int c = accept4(ls_push, NULL, NULL, SOCK_CLOEXEC);
            if (c >= 0) {
                if (client >= 0) close(client);
                client = c;
                ring_r = ring_n = 0;          /* new producer (or a seek) starts fresh */
                started = 0;                  /* and rebuilds the 400 ms lead first */
                say("producer connected", c, 0);
            }
        }
        if (p[i_mix].revents & POLLIN) {
            int c = accept4(ls_mix, NULL, NULL, SOCK_CLOEXEC);
            if (c >= 0) {
                int slot = -1;
                for (int i = 0; i < MAX_MIX; i++)
                    if (mix_chans[i].fd < 0 && mix_chans[i].n == 0) { slot = i; break; }
                if (slot < 0) {
                    close(c);
                    say("mix busy, rejected", c, MAX_MIX);
                } else if (!mix_chans[slot].buf && !(mix_chans[slot].buf = malloc(RING_BYTES))) {
                    close(c);
                } else {
                    mix_chans[slot].fd = c;
                    mix_chans[slot].r = mix_chans[slot].n = 0;
                    say("mix connected", slot, c);
                }
            }
        }
        if (p[i_pull].revents & POLLIN) {
            int c = accept4(ls_pull, NULL, NULL, SOCK_CLOEXEC);
            if (c >= 0) {
                int slot = -1;
                for (int i = 0; i < MAX_PULL; i++) if (pulls[i] < 0) { slot = i; break; }
                if (slot < 0) { close(c); say("pull busy, rejected", c, MAX_PULL); }
                else { pulls[slot] = c; req_have[slot] = 0; last_pull = now_us(); say("pull connected", slot, c); }
            }
        }
        if (i_cli >= 0 && (p[i_cli].revents & (POLLIN | POLLHUP | POLLERR))) {
            int n = ring_fill(client);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                close(client);
                client = -1;
                say("producer gone", (long)ring_n, 0);
            }
        }
        for (int i = 0; i < MAX_MIX; i++) {
            int idx = i_ch[i];
            if (idx >= 0 && (p[idx].revents & (POLLIN | POLLHUP | POLLERR))) {
                int n = chan_fill(&mix_chans[i]);
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                    close(mix_chans[i].fd);
                    mix_chans[i].fd = -1;
                    say("mix gone", i, (long)mix_chans[i].n);
                    if (mix_chans[i].n == 0 && mix_chans[i].buf) {
                        free(mix_chans[i].buf);
                        mix_chans[i].buf = NULL;
                        mix_chans[i].r = 0;
                    }
                }
            }
        }
        for (int i = 0; i < MAX_PULL; i++) {
            int idx = i_pc[i];
            if (idx < 0 || !(p[idx].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            ssize_t n = read(pulls[i], (uint8_t *)&req[i] + req_have[i], (size_t)(4 - req_have[i]));
            if (n <= 0) {
                close(pulls[i]);
                pulls[i] = -1;
                req_have[i] = 0;
                say("pull gone", i, 0);
                continue;
            }
            req_have[i] += (int)n;
            if (req_have[i] < 4) continue;
            req_have[i] = 0;
            size_t want = (size_t)req[i];
            if (want > MAX_REQ * 4) want = MAX_REQ * 4;
            if (serve_pull(pulls[i], want, client >= 0, &started, &underrun_bytes) != 0) {
                close(pulls[i]);
                pulls[i] = -1;
                say("pull write failed", i, errno);
            }
        }
        int64_t now = now_us();
        if (client >= 0) {
            /* audio_service stopped asking (its stream ended, or it was restarted):
             * hand it a fresh path so the shim is opened again */
            if (now - last_pull > 10000000 && served == 0) {
                say("reader idle, re-arm", (long)((now - last_pull) / 1000), (long)stream_idx);
                start_stream();
                last_pull = now;
            } else if (served > (long long)DECLARED - BPS * 60) {
                say("stream almost full, re-arm", (long)stream_idx, (long)served);
                start_stream();
            }
        }
        if (now >= underrun_report) {
            underrun_report = now + 5000000;
            static long long last_served;
            if (served != last_served || underrun_bytes) {
                say("served KB / underrun ms / ring KB",
                    (long)(served / 1024), (long)(underrun_bytes * 1000 / BPS));
                printf("[audiod]   ring %ld KB, producer %d\n", (long)(ring_n / 1024), client >= 0);
                fflush(stdout);
            }
            last_served = served;
            underrun_bytes = 0;
        }
    }
}
