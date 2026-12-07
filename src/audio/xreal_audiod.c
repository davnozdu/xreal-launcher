/* xreal_audiod - one continuous audio stream to the glasses speakers.
 *
 * The firmware only plays WAV files (NRAudioPlayWavFile -> audio_service), which made every
 * player cut audio into clips (audible joints every few seconds, no clean seeking). With
 * xreal_audio_shim.so preloaded into audio_service, a WAV file that is still being written
 * plays as a stream: audio_service waits at the end of the file instead of stopping.
 *
 * This daemon owns that endless file (/tmp/xreal-live-N.wav, 48 kHz stereo s32le), keeps it
 * LEAD_BYTES ahead of audio_service's read position (its clock, not ours: pacing by our
 * clock let the reader fall minutes behind), and fills it from whichever producer
 * is connected to the UNIX socket /tmp/xreal-audiod.sock (raw s32le stereo 48 kHz PCM).
 * No producer -> silence. The stream never pauses: after the shim had handed out silence
 * on its own, audio_service did not read the file again. A watchdog starts a new stream
 * if audio_service stops reading this one. A new connection drops what is still buffered,
 * so a player seeks by reconnecting. */
#define _GNU_SOURCE
#include <dirent.h>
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
#define MAX_MIX 4
#define RATE 48000
#define FRAME 8                       /* stereo s32le */
#define BPS (RATE * FRAME)            /* 384000 bytes per second */
static int LEAD_MS = 100;            /* /usrdata/opt/var/audiod-lead-ms overrides */
#define LEAD_BYTES (BPS * 150 / 1000)   /* where a skip puts the reader, behind the end */
#define MAX_LAG (BPS * 450 / 1000)      /* reader further behind than this: skip forward */
#define RING_BYTES (BPS * 2)            /* 768 KiB = 2 s PCM cache per channel */
#define RING_HIGH (BPS * 3 / 10)      /* stop reading the producer above 300 ms buffered */
#define MIX_RING_HIGH (BPS * 3 / 2)   /* mix channels cache up to 1.5 s ahead */
#define DECLARED 0x7FFF0000u          /* data bytes per stream file: ~93 min */
#define STALL_US 2500000        /* no reading progress for this long: start a new stream */

struct sockaddr_un_ { unsigned short family; char path[108]; };

static uint8_t ring[RING_BYTES];
static size_t ring_r, ring_n;
static int (*play_wav)(const char *);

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
    unlink("/tmp/xreal-live.skip");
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

/* where audio_service is reading our file (its fd for that path), -1 if not open */
static long long reader_pos(const char *path) {
    static char svc[24];
    if (!svc[0] || access(svc, F_OK) != 0) {
        svc[0] = 0;
        DIR *proc = opendir("/proc");
        struct dirent *e;
        while (proc && (e = readdir(proc))) {
            if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
            char p[64], comm[32] = {0};
            snprintf(p, sizeof(p), "/proc/%s/comm", e->d_name);
            int fd = open(p, O_RDONLY);
            if (fd < 0) continue;
            ssize_t n = read(fd, comm, sizeof(comm) - 1);
            close(fd);
            if (n > 0 && !strncmp(comm, "audio_service", 13)) {
                snprintf(svc, sizeof(svc), "/proc/%s", e->d_name);
                break;
            }
        }
        if (proc) closedir(proc);
        if (!svc[0]) return -1;
    }
    char fdir[48];
    snprintf(fdir, sizeof(fdir), "%s/fd", svc);
    DIR *d = opendir(fdir);
    struct dirent *e;
    long long pos = -1;
    while (d && (e = readdir(d))) {
        char link[80], target[96];
        snprintf(link, sizeof(link), "%s/%s", fdir, e->d_name);
        ssize_t n = readlink(link, target, sizeof(target) - 1);
        if (n <= 0) continue;
        target[n] = 0;
        if (strncmp(target, path, strlen(path))) continue;
        char info[80], buf[128] = {0};
        snprintf(info, sizeof(info), "%s/fdinfo/%s", svc, e->d_name);
        int fd = open(info, O_RDONLY);
        if (fd < 0) continue;
        if (read(fd, buf, sizeof(buf) - 1) > 0) {               /* "pos:\t<n>" */
            const char *c = buf + 4;
            while (*c == ' ' || *c == '\t') c++;
            pos = 0;
            while (*c >= '0' && *c <= '9') pos = pos * 10 + (*c++ - '0');
        }
        close(fd);
        break;
    }
    if (d) closedir(d);
    return pos;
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

/* xreal_audiod --send|--mix <file|->: stream raw s32le stereo 48 kHz PCM into the daemon */
static int send_main(const char *src, const char *sock_path) {
    int in = strcmp(src, "-") ? open(src, O_RDONLY) : 0;
    int s = socket(1, SOCK_STREAM, 0);
    struct sockaddr_un_ addr = {.family = 1};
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

static int listen_unix(const char *path, int backlog) {
    int ls = socket(1 /* AF_UNIX */, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un_ addr = {.family = 1};
    snprintf(addr.path, sizeof(addr.path), "%s", path);
    unlink(path);
    if (ls < 0 || bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(ls, backlog) != 0) {
        if (ls >= 0) close(ls);
        return -1;
    }
    return ls;
}

int main(int argc, char **argv) {
    if (argc > 2 && !strcmp(argv[1], "--send")) return send_main(argv[2], SOCK_PATH);
    if (argc > 2 && !strcmp(argv[1], "--mix")) return send_main(argv[2], MIX_SOCK_PATH);
    mix_init();
    {
        char v[16] = {0};
        int f = open("/usrdata/opt/var/audiod-lead-ms", O_RDONLY);
        if (f >= 0) {
            if (read(f, v, sizeof(v) - 1) > 0) {
                int ms = 0;
                for (char *c = v; *c >= '0' && *c <= '9'; c++) ms = ms * 10 + (*c - '0');
                if (ms >= 20 && ms <= 3000) LEAD_MS = ms;
            }
            close(f);
        }
    }
    if (!dlopen("libstdc++.so.6", RTLD_NOW | RTLD_GLOBAL)) { say("no libstdc++", 0, 0); return 1; }
    void *lib = dlopen("/lib/libaudio.so", RTLD_NOW | RTLD_GLOBAL);
    play_wav = lib ? (int (*)(const char *))dlsym(lib, "NRAudioPlayWavFile") : NULL;
    if (!play_wav) { say("no NRAudioPlayWavFile", 0, 0); return 1; }

    int ls = listen_unix(SOCK_PATH, 2);
    int ls_mix = listen_unix(MIX_SOCK_PATH, MAX_MIX);
    if (ls < 0 || ls_mix < 0) {
        say("socket failed", errno, 0);
        return 1;
    }
    say("listening (mixer ready), lead ms", LEAD_MS, MAX_MIX);

    struct stream cur = {.fd = -1};
    long long underrun_bytes = 0;
    int64_t underrun_report = 0;
    int client = -1, paused = 1, next_index = 0;
    static uint8_t out[BPS / 10];
    static uint8_t mix_tmp[BPS / 10];

    for (;;) {
        struct pollfd p[3 + MAX_MIX];
        int nfds = 0;
        p[nfds++] = (struct pollfd){.fd = ls, .events = POLLIN};
        p[nfds++] = (struct pollfd){.fd = ls_mix, .events = POLLIN};
        int cli_idx = -1;
        if (client >= 0) {
            cli_idx = nfds;
            p[nfds++] = (struct pollfd){.fd = client, .events = ring_n < RING_HIGH ? POLLIN : 0};
        }
        int mix_idx[MAX_MIX];
        int any_mix = 0;
        for (int i = 0; i < MAX_MIX; i++) {
            mix_idx[i] = -1;
            if (mix_chans[i].fd >= 0) {
                any_mix = 1;
                mix_idx[i] = nfds;
                p[nfds++] = (struct pollfd){
                    .fd = mix_chans[i].fd,
                    .events = mix_chans[i].n < MIX_RING_HIGH ? POLLIN : 0,
                };
            } else if (mix_chans[i].n > 0) {
                any_mix = 1;
            }
        }
        /* Power-saving poll timeout:
         * - Idle before stream start / paused: -1 (0 wakeups/sec!)
         * - Stream active but no clients feeding audio: 50 ms (20 Hz silence keepalive)
         * - Active playback: 12 ms (~83 Hz, plenty for 100 ms lead / 2 s ring) */
        int poll_ms = (!cur.active || paused) ? -1 : ((client < 0 && !any_mix && ring_n == 0) ? 50 : 12);
        poll(p, (nfds_t)nfds, poll_ms);
        int64_t now = now_us();

        if (p[0].revents & POLLIN) {
            int c = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
            if (c >= 0) {
                if (client >= 0) close(client);
                client = c;
                ring_r = ring_n = 0;           /* a new producer (or a seek) starts fresh */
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
        if (p[1].revents & POLLIN) {
            int c = accept4(ls_mix, NULL, NULL, SOCK_CLOEXEC);
            if (c >= 0) {
                int slot = -1;
                for (int i = 0; i < MAX_MIX; i++) {
                    if (mix_chans[i].fd < 0 && mix_chans[i].n == 0) { slot = i; break; }
                }
                if (slot < 0) {
                    close(c);
                    say("mix busy, rejected", c, MAX_MIX);
                } else {
                    if (!mix_chans[slot].buf) mix_chans[slot].buf = malloc(RING_BYTES);
                    if (!mix_chans[slot].buf) {
                        close(c);
                    } else {
                        mix_chans[slot].fd = c;
                        mix_chans[slot].r = mix_chans[slot].n = 0;
                        say("mix connected", slot, c);
                        if (!cur.active) {
                            if (stream_start(&cur, next_index++) != 0) { say("stream start failed", errno, 0); return 1; }
                        } else if (paused) {
                            cur.t0 = now - (int64_t)cur.written * 1000000 / BPS + LEAD_MS * 1000;
                        }
                        paused = 0;
                    }
                }
            }
        }
        if (cli_idx >= 0 && (p[cli_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            int n = ring_fill(client);
            /* (a stray "if (n > 0)" here hid the EOF: a player that had gone kept the socket
             * readable at HUP and the loop spun at 100-150 % CPU until the next producer) */
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                close(client);
                client = -1;
                say("producer gone", (long)ring_n, 0);
            }
        }
        for (int i = 0; i < MAX_MIX; i++) {
            int idx = mix_idx[i];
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
        if (cur.active && paused && now - cur.t0 > (int64_t)(DECLARED / BPS - 30) * 1000000) {
            /* idle for ~90 min: audio_service reaches the declared end by itself; start over next time */
            close(cur.fd);
            cur.active = 0;
            unlink(cur.path);
            say("idle stream retired", cur.index, 0);
        }
        if (!cur.active || paused) continue;

        /* real-time pacing, LEAD_MS ahead (feeding at audio_service's read pace inserted
         * gaps: it reads in bursts). If its reader falls behind by more than MAX_LAG,
         * the shim jumps it forward to LEAD_BYTES behind the end (one short cut). */
        int64_t target = (now - cur.t0 + LEAD_MS * 1000) * BPS / 1000000;
        target &= ~(int64_t)(FRAME - 1);
        static int64_t lag_at;
        if (now - lag_at >= 500000) {
            lag_at = now;
            long long rpos = reader_pos(cur.path);
            if (rpos >= 44 && (long long)cur.written - (rpos - 44) > MAX_LAG) {
                long long to = 44 + ((long long)cur.written - LEAD_BYTES) / FRAME * FRAME;
                char num[24];
                int len = snprintf(num, sizeof(num), "%lld", to);
                int sf = open("/tmp/xreal-live.skip.new", O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (sf >= 0) {
                    if (write(sf, num, (size_t)len) == len) rename("/tmp/xreal-live.skip.new", "/tmp/xreal-live.skip");
                    close(sf);
                }
                say("reader behind, ms / skip to", (long)(((long long)cur.written - (rpos - 44)) * 1000 / BPS), (long)to);
            }
        }
        while ((int64_t)cur.written < target) {
            size_t n = (size_t)(target - cur.written);
            if (n > sizeof(out)) n = sizeof(out);
            size_t got = ring_take(out, n);
            if (got < n) memset(out + got, 0, n - got);   /* underrun / no producer: silence */
            if (client >= 0 && got < n) underrun_bytes += n - got;
            for (int i = 0; i < MAX_MIX; i++) {
                if (!mix_chans[i].buf || mix_chans[i].n == 0) continue;
                size_t mg = chan_take(&mix_chans[i], mix_tmp, n);
                if (mg > 0) mix_add_s32(out, mix_tmp, mg & ~(size_t)3);
            }
            if (write_all(cur.fd, out, n) != 0) { say("write failed", errno, 0); break; }
            cur.written += (uint32_t)n;
        }

        if (now >= underrun_report) {
            underrun_report = now + 5000000;
            if (underrun_bytes) say("underrun ms in 5 s (producer late)", (long)(underrun_bytes * 1000 / BPS), (long)ring_n);
            underrun_bytes = 0;
        }
        /* watchdog: audio_service must keep reading; otherwise start a new stream */
        static int64_t check_at, progress_at;
        static long long last_pos = -2;
        if (now >= check_at) {
            check_at = now + 500000;
            long long pos = reader_pos(cur.path);
            if (pos != last_pos) { last_pos = pos; progress_at = now; }
            else if (now - progress_at > STALL_US && now - cur.t0 > 3000000) {
                say("audio_service stopped reading, new stream; pos", (long)pos, (long)cur.written);
                /* Seen after a reboot: audio_service takes the first 8 KB of every new stream and
                 * then reads nothing. New streams do not help, only restarting it does: after
                 * three such streams in a row, ask audiod.sh for that and leave. */
                static int dead_streams;
                dead_streams = pos < 64 * 1024 ? dead_streams + 1 : 0;
                if (dead_streams >= 3) {
                    int sf = open("/tmp/xreal-audio-stuck", O_WRONLY | O_CREAT | O_TRUNC, 0644);
                    if (sf >= 0) close(sf);
                    say("audio_service is stuck, asking for its restart", dead_streams, 0);
                    unlink(cur.path);
                    return 3;
                }
                close(cur.fd);
                unlink(cur.path);
                cur.active = 0;
                if (stream_start(&cur, next_index++) != 0) return 1;
                last_pos = -2;
                progress_at = now;
            }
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
