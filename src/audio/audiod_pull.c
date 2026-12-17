/* audio_service clocks the mix in 60 ms blocks via the preload shim.
 * libaudio validates a path, so we expose a sparse memfd with a WAV header.
 * All PCM travels over sockets. Never write sample data into the memfd.
 *
 * Producers keep the old interface:
 *   /tmp/xreal-audiod.sock      one player, raw s32le stereo 48 kHz PCM (a reconnect seeks)
 *   /tmp/xreal-audiod-mix.sock  up to MAX_MIX short channels (UI sounds, TTS), summed in
 *   /tmp/xreal-audiod.pull.sock the shim asks for PCM, silence when there is none
 *
 * No producer -> silence. audio_service never waits longer than its own read loop.
 *
 * The stream exists only while something plays: audio_service lets just the newest mix
 * entry through, so a running stream mutes host USB audio (DP from a laptop, a phone).
 * A producer starts it; LINGER after the last one leaves we close the pull sockets and the
 * shim ends the stream, and host audio comes back. PCM that arrives before audio_service
 * pulls is dropped: the player writes against its video clock, a backlog would stay late.
 */
#define _GNU_SOURCE
#include <signal.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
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
#define RING_HIGH (BPS * 120 / 1000)
#define MIX_RING_HIGH (BPS * 3 / 2) /* each mix channel may run 1.5 s ahead */
#define MAX_REQ 65536
#define DECLARED 0x7FFF0000u
#define PREFILL_MS 60
#define PREFILL_BYTES (BPS * PREFILL_MS / 1000)
#define LINGER_PLAYER_US 8000000   /* after a player: covers pause/seek reconnects */
#define LINGER_MIX_US 1500000      /* after UI sounds / TTS only */
#define REARM_US 3000000           /* a started stream that is not pulled is asked again */
/* Lip-sync budget. Everything the producer has written but the reader has not pulled sits in
 * front of the DAC, so it IS the audio delay: the ring (<= RING_HIGH) plus whatever the
 * producer's socket buffers. A socket left at the default keeps ~0.6 s of audio on this box
 * (net.core.rmem_default = 229376), and one hiccup pushes it there for good - the picture then
 * runs ahead of the sound until a pause reconnects the producer. So cap the socket. */
#define SOCK_KEEP (BPS * 120 / 1000)  /* audio allowed to wait in the producer socket */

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

/* in_flight counts what the reader has taken in and not yet played (the ring), and the log
 * line adds the socket queue from FIONREAD: ring + socket is the audio delay the wearer hears,
 * and it is the only place that delay is visible ("the sound drifts late" has no symptom until
 * someone notices the lips). */
static size_t in_flight;

static void in_flight_sub(size_t n) { in_flight = in_flight > n ? in_flight - n : 0; }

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
    in_flight_sub(got);
    return got;
}

/* drop the buffered PCM without playing it (a new producer or a restarted stream) */
static void ring_clear(void) {
    in_flight_sub(ring_n);
    ring_r = ring_n = 0;
}

static size_t ring_drop(size_t n) {
    size_t d = n < ring_n ? n : ring_n;
    ring_r = (ring_r + d) % RING_BYTES;
    ring_n -= d;
    in_flight_sub(d);
    return d;
}

static int ring_fill(int fd) {
    size_t space = ring_n < RING_HIGH ? RING_HIGH - ring_n : 0;
    if (!space) { errno = EAGAIN; return -1; }   /* full is not the end of the stream */
    size_t w = (ring_r + ring_n) % RING_BYTES;
    size_t chunk = RING_BYTES - w;
    if (chunk > space) chunk = space;
    ssize_t n = read(fd, ring + w, chunk);
    if (n > 0) { ring_n += (size_t)n; in_flight += (size_t)n; }
    return (int)n;
}

/* AF_UNIX stream sockets ignore SO_RCVBUF on the reading side: their queue is bounded only by
 * the sender's wmem (6 MB here = ~16 s of audio). A player that once wrote a burst ahead of
 * the picture - after a stall, a re-anchored clock, a seek - would therefore keep the sound
 * that far behind for the rest of the film, which is exactly what a pause "fixes" by dropping
 * the socket. So drain and throw away whatever waits beyond SOCK_KEEP: the delay in front of
 * the DAC stays 120 ms (ring) + <=120 ms (socket), the budget the player compensates. */
static void trim_socket(int fd) {
    int pending = 0;
    if (fd < 0 || ioctl(fd, FIONREAD, &pending) != 0) return;
    int over = pending - (int)SOCK_KEEP;
    if (over <= 0) return;
    static uint8_t junk[16384];
    long dropped = 0;
    while (over > 0) {
        size_t want = over < (int)sizeof(junk) ? (size_t)over : sizeof(junk);
        ssize_t n = read(fd, junk, want);
        if (n <= 0) break;
        over -= (int)n;
        dropped += (long)n;
    }
    if (dropped) say("producer queue trimmed ms / left", (long)(dropped * 1000 / BPS), 0);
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
static int write_header(int fd) {
    uint8_t h[44];
    memcpy(h, "RIFF", 4); put_le(h + 4, DECLARED + 36); memcpy(h + 8, "WAVEfmt ", 8);
    put_le(h + 16, 16); h[20] = 1; h[21] = 0; h[22] = 2; h[23] = 0;      /* PCM, stereo */
    put_le(h + 24, RATE); put_le(h + 28, BPS); h[32] = FRAME; h[33] = 0; h[34] = 32; h[35] = 0;
    memcpy(h + 36, "data", 4); put_le(h + 40, DECLARED);
    if (write_all(fd, h, sizeof(h)) != 0) return -1;
    return ftruncate(fd, (off_t)(DECLARED + 44));
}

static int current = -1;
static void stop_stream(void) {
    if (current >= 0) close(current);
    current = -1;
}
static int start_stream(void) {
    if (!play_wav) return -1;
    int m = syscall(SYS_memfd_create, "xr-pcm", 1 /* MFD_CLOEXEC */);
    if (m < 0) return -1;
    if (write_header(m) != 0) { close(m); return -1; }
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/fd/%d", getpid(), m);
    int rc = play_wav(path);
    say("play_wav index rc", stream_idx++, rc);
    if (rc) { close(m); return rc; }
    if (current >= 0) close(current);
    current = m;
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

/* Audio that was missing when its moment came is dropped, never played later: inserting
 * silence and then playing the late samples shifts the whole stream behind the picture, and
 * nothing corrects it until a pause reconnects the producer. This is the debt in bytes still
 * to be skipped from the producer's stream (single-threaded, like the rest of the daemon). */
static size_t skip_bytes;

/* One complete hardware request, with silence for missing frames. */
static int serve_pull(int fd, size_t count, int real, int client, int *started, long long *underrun) {
    static uint8_t out[MAX_REQ];
    static uint8_t mix_tmp[MAX_REQ];
    int producer = client >= 0;
    { static int64_t last; if (now_us() - last > 2000000) { last = now_us(); say("serve req bytes", (long)count, 0); } }

    /* settle the debt first: whatever arrives now is newer than the silence just served */
    while (real && skip_bytes) {
        skip_bytes -= ring_drop(skip_bytes);
        if (!skip_bytes) break;
        if (producer && ring_fill(client) > 0) continue;
        break;                       /* producer still late: keep the rest pending */
    }

    size_t left = count;
    while (left) {
        size_t n = left < sizeof(out) ? left : sizeof(out);
        // hardware paced
        size_t got = 0;
        if (!real) { /* an older stream that is being replaced: it must not eat our PCM */
            memset(out, 0, n);
            if (write_all(fd, out, n) != 0) return -1;
            left -= n;
            continue;
        }
        if (*started || ring_n >= PREFILL_BYTES || (!producer && ring_n)) {
            *started = 1;
            got = ring_take(out, n);
        }
        if (got < n) {
            memset(out + got, 0, n - got);
            if (producer && *started) {
                *underrun += (long long)(n - got);
                skip_bytes += n - got;
                if (skip_bytes > BPS) skip_bytes = BPS;   /* never drop more than a second */
            }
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
    signal(SIGPIPE,SIG_IGN);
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
    /* no stream until something plays: a stream left by a previous daemon is ended by
     * refusing its pull connection below */
    int streaming = 0;
    int64_t stream_since = 0, last_player = 0, last_mix = 0;
    int newest = -1, fed = 0;   /* fed: audio_service has pulled this stream */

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
        if (client >= 0 && ring_n < RING_HIGH) {
            p[nfds] = (struct pollfd){.fd = client, .events = POLLIN};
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
        poll(p, (nfds_t)nfds, streaming ? 500 : client >= 0 ? 1000 : -1);

        if (p[i_push].revents & POLLIN) {
            int c = accept4(ls_push, NULL, NULL, SOCK_CLOEXEC);
            if (c >= 0) {
                if (client >= 0) close(client);
                client = c;
                i_cli = -1; /* poll result belongs to previous producer */
                ring_clear();                 /* new producer (or a seek) starts fresh */
                skip_bytes = 0;
                started = 0;                  /* and rebuilds the 60 ms lead first */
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
                struct timeval timeout = {.tv_usec = 20000};
                setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
                if (!streaming) { close(c); say("pull without stream, ended", c, 0); }
                else if (slot < 0) { close(c); say("pull busy, rejected", c, MAX_PULL); }
                else {
                    pulls[slot] = c; req_have[slot] = 0; newest = slot; fed = 1; last_pull = now_us();
                    say("pull connected", slot, c);
                }
            }
        }
        if (i_cli >= 0 && (p[i_cli].revents & (POLLIN | POLLHUP | POLLERR))) {
            int n = ring_fill(client);
            int pulled = 0;
            for (int i = 0; i < MAX_PULL; i++) if (pulls[i] >= 0) pulled = 1;
            /* not pulled yet (stream starting): do not build a backlog; a shim that only
             * reconnects after a timeout keeps the ring */
            if (!pulled && (!fed || now_us() - last_pull > 300000)) { ring_clear(); skip_bytes = 0; }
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
            if (serve_pull(pulls[i], want, i == newest, client, &started, &underrun_bytes) != 0) {
                close(pulls[i]);
                pulls[i] = -1;
                say("pull write failed", i, errno);
            }
        }
        int64_t now = now_us();
        if (client >= 0) {
            static int64_t trim_at;
            if (now >= trim_at) { trim_at = now + 250000; trim_socket(client); }
        }
        int mixing = 0;
        for (int i = 0; i < MAX_MIX; i++) if (mix_chans[i].fd >= 0 || mix_chans[i].n) mixing = 1;
        if (client >= 0 || ring_n) last_player = now;
        if (mixing) last_mix = now;
        int need = client >= 0 || ring_n || mixing;
        if (need && !streaming) {
            for (int i = 0; i < MAX_PULL; i++)      /* a stale stream: end it */
                if (pulls[i] >= 0) { close(pulls[i]); pulls[i] = -1; req_have[i] = 0; }
            newest = -1;
            ring_clear();
            started = 0;
            if (start_stream() == 0) {
                streaming = 1;
                fed = 0;
                stream_since = last_pull = now;
                say("stream started", client >= 0, mixing);
            }
        } else if (streaming && !need &&
                   now - last_player > LINGER_PLAYER_US && now - last_mix > LINGER_MIX_US) {
            for (int i = 0; i < MAX_PULL; i++)      /* the shim ends the stream on EOF */
                if (pulls[i] >= 0) { close(pulls[i]); pulls[i] = -1; req_have[i] = 0; }
            newest = -1;
            stop_stream();
            streaming = 0;
            say("stream ended, host audio back", (long)((now - stream_since) / 1000), 0);
        } else if (streaming && now - last_pull > REARM_US) {
            /* audio_service is not asking (the open failed, or it was restarted) */
            say("reader idle, re-arm", (long)((now - last_pull) / 1000), (long)stream_idx);
            start_stream();
            last_pull = now;
        }   /* no re-arm by length: the shim keeps a served stream from running out */
        if (now >= underrun_report) {
            underrun_report = now + 5000000;
            static long long last_served;
            if (served != last_served || underrun_bytes) {
                say("served KB / underrun ms / ring KB",
                    (long)(served / 1024), (long)(underrun_bytes * 1000 / BPS));
                int pending = 0;
                if (client >= 0 && ioctl(client, FIONREAD, &pending) != 0) pending = 0;
                printf("[audiod]   ring %ld KB, sock %ld KB, in flight %ld ms "
                       "(= ring+sock %ld ms), skip %ld ms, producer %d\n",
                       (long)(ring_n / 1024), (long)(pending / 1024), (long)(in_flight * 1000 / BPS),
                       (long)((ring_n + (size_t)pending) * 1000 / BPS),
                       (long)(skip_bytes * 1000 / BPS), client >= 0);
                fflush(stdout);
            }
            last_served = served;
            underrun_bytes = 0;
        }
    }
}
