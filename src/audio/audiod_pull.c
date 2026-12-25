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

#include "xreal_phone_audio.h"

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
#define RING_HIGH_STEAM (BPS * 200 / 1000)   /* a 60 ms pull, the reserve and a late burst */
#define MIX_RING_HIGH (BPS * 3 / 2) /* each mix channel may run 1.5 s ahead */
#define MAX_REQ 65536
#define DECLARED 0x7FFF0000u
#define PREFILL_MS 60
#define PREFILL_BYTES (BPS * PREFILL_MS / 1000)
#define LINGER_PLAYER_US 8000000   /* after a player: covers pause/seek reconnects */
#define LINGER_MIX_US 1500000      /* after UI sounds / TTS only */
#define REARM_US 3000000           /* a started stream that is not pulled is asked again */
/* Lip-sync budget. Everything the producer has written but the reader has not pulled sits in
 * front of the DAC, so it IS the audio delay: the ring (<= RING_HIGH, 120 ms = two 60 ms
 * hardware pulls) plus whatever the producer's socket buffers. Trim only with hysteresis
 * (pending > SOCK_HIGH -> trim down to SOCK_KEEP, frame-aligned): trimming at the exact cap
 * chops 1 ms out of the normal 20 ms / 60 ms write-vs-pull sawtooth several times a second,
 * producing audible clicks. */
#define SOCK_KEEP (BPS * 20 / 1000)   /* target socket queue after a trim (multiple of FRAME) */
#define SOCK_HIGH (BPS * 100 / 1000)  /* only trim if socket queue exceeds this (hysteresis) */

struct sockaddr_un_ { unsigned short family; char path[108]; };

static uint8_t ring[RING_BYTES];
static size_t ring_r, ring_n;
static int lead_on;                 /* the producer is Steam Link */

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
    size_t high = lead_on ? RING_HIGH_STEAM : RING_HIGH;
    size_t space = ring_n < high ? high - ring_n : 0;
    if (!space) { errno = EAGAIN; return -1; }   /* full is not the end of the stream */
    size_t w = (ring_r + ring_n) % RING_BYTES;
    size_t chunk = RING_BYTES - w;
    if (chunk > space) chunk = space;
    /* Never wait for the producer: the shim gives up after 20 ms, plays silence, and that hole
     * becomes new debt, whose settling waited here again: half a minute of broken sound. */
    ssize_t n = recv(fd, ring + w, chunk, MSG_DONTWAIT);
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
    if (pending <= (int)SOCK_HIGH) return;
    int over = (pending - (int)SOCK_KEEP) & ~(int)(FRAME - 1);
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

/* Steam Link: the reserve in front of the DAC is pure delay behind the picture, but Wi-Fi holds
 * packets back for 50 ms and more, and a reserve shorter than that is broken sound. So it follows
 * the link: a hole raises the floor by its length (late sound then stays as reserve instead of
 * being dropped as debt), and what 15 s of pulls never touched is taken off again, 5 ms at a
 * time with a crossfade. Films are left alone: the player compensates the fixed delay. */
#define LEAD_MIN (BPS * 15 / 1000)
#define LEAD_MAX (BPS * 100 / 1000)
#define LEAD_CUT (BPS * 5 / 1000)
#define LEAD_PULLS 250                /* 15 s of 60 ms pulls */
static int lead_pulls;
static size_t lead_floor = LEAD_MIN, lead_base = LEAD_MIN, lead_least, lead_excess;

/* What the Steam client says about the link (/tmp/xreal-steam-link: usb or wifi). Starting Wi-Fi
 * from the cable's 15 ms meant holes at the start of every session until the floor was learned. */
#define LEAD_WIFI_START (BPS * 80 / 1000)
#define LEAD_WIFI_MIN (BPS * 70 / 1000)
static void lead_link(int cable) {
    size_t base = cable ? LEAD_MIN : LEAD_WIFI_MIN;
    if (base != lead_base) lead_floor = base;              /* another link: forget what was learned */
    lead_base = base;
    if (!cable && lead_floor < LEAD_WIFI_START) lead_floor = LEAD_WIFI_START;
}

static int link_is_cable(void) {
    char kind[8] = "";
    int f = open("/tmp/xreal-steam-link", O_RDONLY | O_CLOEXEC);
    if (f < 0) return 0;
    ssize_t n = read(f, kind, sizeof(kind) - 1);
    close(f);
    return n >= 3 && !strncmp(kind, "usb", 3);
}

/* the first pull takes 60 ms at once: the reserve has to be there on top of it */
static size_t prefill(void) { return PREFILL_BYTES + (lead_on ? lead_floor : 0); }

/* a new producer; the floor learned on this link stays */
static void lead_reset(int on) {
    lead_on = on;
    lead_pulls = 0;
    lead_least = RING_BYTES;
    lead_excess = 0;
}

static int32_t *ring_at(size_t offset) { return (int32_t *)(ring + (ring_r + offset) % RING_BYTES); }

/* before a pull is served: shorten the ring by one crossfaded slice */
static void lead_cut(size_t count) {
    if (!lead_on || lead_excess < LEAD_CUT || ring_n < count + lead_floor + 2 * LEAD_CUT) return;
    int frames = LEAD_CUT / FRAME;
    for (int i = 0; i < frames; i++) {
        int32_t *a = ring_at((size_t)i * FRAME), *b = ring_at(LEAD_CUT + (size_t)i * FRAME);
        for (int c = 0; c < 2; c++)
            b[c] = (int32_t)(((int64_t)a[c] * (frames - i) + (int64_t)b[c] * i) / frames);
    }
    ring_drop(LEAD_CUT);
    lead_excess -= LEAD_CUT;
}

/* after a pull: hole = bytes that had to be filled with silence */
static void lead_watch(size_t hole) {
    if (!lead_on) return;
    if (hole) {
        lead_floor += hole + LEAD_CUT;
        if (lead_floor > LEAD_MAX) lead_floor = LEAD_MAX;
        lead_reset(1);
        say("steam hole ms / reserve ms", (long)(hole * 1000 / BPS), (long)(lead_floor * 1000 / BPS));
        return;
    }
    if (ring_n < lead_least) lead_least = ring_n;
    if (++lead_pulls < LEAD_PULLS) return;
    lead_excess = 0;
    if (lead_least >= LEAD_MIN + LEAD_CUT) {
        if (lead_floor >= lead_base + LEAD_CUT) lead_floor -= LEAD_CUT;
        lead_excess = lead_least - LEAD_MIN;
        say("steam unused ms / reserve ms", (long)(lead_least * 1000 / BPS), (long)(lead_floor * 1000 / BPS));
    }
    lead_pulls = 0;
    lead_least = RING_BYTES;
}

static int peer_is(int fd, const char *want) {
#ifdef SO_PEERCRED
    struct { int pid, uid, gid; } peer = {0};
    socklen_t size = sizeof(peer);
    char path[48], name[32] = "";
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0) return 0;
    snprintf(path, sizeof(path), "/proc/%d/comm", peer.pid);
    int f = open(path, O_RDONLY | O_CLOEXEC);
    if (f < 0) return 0;
    ssize_t n = read(f, name, sizeof(name) - 1);
    close(f);
    return n > 0 && !strncmp(name, want, strlen(want));
#else
    (void)fd; (void)want;
    return 0;
#endif
}
static int is_steam(int fd) { return peer_is(fd, "xreal-steamlink"); }

/* Sound over the phone for producers that know nothing about it (Steam Link, Boosteroid): their
 * PCM goes on as it comes. MiniPlay talks to the phone itself, with a time for every sample;
 * when it connects here it has already decided for the glasses. Mix channels stay here. */
static struct xr_phone phone;
static int phone_fd = -1, phone_ok;   /* phone_ok: this producer may go to the phone */
static uint8_t phone_buf[BPS / 50];
static size_t phone_have;

static void phone_close(void) {
    if (phone_fd >= 0) close(phone_fd);
    phone_fd = -1;
    phone_have = 0;
}

/* returns 1 while the producer belongs to the phone, connected or still dialling */
static int phone_route(int client) {
    int wanted = client >= 0 && phone_ok && xr_phone_wanted();
    if (!wanted) {
        phone_close();
        xr_phone_cancel(&phone);
        return 0;
    }
    if (phone_fd >= 0 && xr_phone_command(phone_fd) < 0) { phone_close(); xr_phone_lost(&phone); }
    if (phone_fd >= 0) return 1;
    int fd = xr_phone_poll(&phone);
    if (fd >= 0) { phone_fd = fd; phone_have = 0; }
    return fd != -1;
}

/* producer -> phone; 0 = the producer is gone */
static int phone_forward(int client) {
    for (;;) {
        ssize_t n = recv(client, phone_buf + phone_have, sizeof(phone_buf) - phone_have, MSG_DONTWAIT);
        if (n == 0) return 0;
        if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
        phone_have += (size_t)n;
        size_t whole = phone_have / FRAME * FRAME;
        /* nobody listens yet: old sound is worth nothing */
        if (phone_fd >= 0 && whole &&
            xr_phone_pcm(phone_fd, (const int32_t *)(const void *)phone_buf, (int)(whole / FRAME), XR_PHONE_ASAP) != 0) {
            phone_close();
            xr_phone_lost(&phone);
            return 1;
        }
        memmove(phone_buf, phone_buf + whole, phone_have - whole);
        phone_have -= whole;
    }
}

/* One complete hardware request, with silence for missing frames. */
static int serve_pull(int fd, size_t count, int real, int client, int *started, long long *underrun) {
    static uint8_t out[MAX_REQ];
    static uint8_t mix_tmp[MAX_REQ];
    int producer = client >= 0;
    { static int64_t last; if (now_us() - last > 2000000) { last = now_us(); say("serve req bytes", (long)count, 0); } }

    /* Settle the debt first: whatever arrives now is newer than the silence just served.
     * Only from what this request does not need. Dropping needed PCM made the next hole, which
     * became new debt, and after one lost packet the sound stayed broken for minutes. A debt
     * nobody can pay (the packets were lost, not late) lapses after about half a second. */
    if (real && skip_bytes) {
        static int unpaid;
        while (producer && ring_fill(client) > 0) {}
        size_t need = count + (lead_on ? lead_floor : 0);
        size_t spare = ring_n > need ? ring_n - need : 0;
        size_t paid = ring_drop(spare < skip_bytes ? spare : skip_bytes);
        skip_bytes -= paid;
        unpaid = paid || !skip_bytes ? 0 : unpaid + 1;
        if (unpaid > 8) { skip_bytes = 0; unpaid = 0; }
    }

    long long holes = *underrun;
    if (real && producer && *started) {
        while (ring_fill(client) > 0) {}
        lead_cut(count);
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
        if (*started || ring_n >= prefill() || (!producer && ring_n)) {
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
    if (real && producer && *started) lead_watch((size_t)(*underrun - holes));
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
        static int relayed;
        int relay = phone_route(client);
        if (relay != relayed) {          /* another output: nothing of the old one is worth keeping */
            relayed = relay;
            ring_clear();
            skip_bytes = 0;
            started = 0;
        }
        struct pollfd p[3 + 1 + MAX_MIX + MAX_PULL];
        int nfds = 0;
        int i_push, i_mix, i_pull, i_cli = -1;
        int i_ch[MAX_MIX], i_pc[MAX_PULL];
        p[nfds] = (struct pollfd){.fd = ls_push, .events = POLLIN}; i_push = nfds++;
        p[nfds] = (struct pollfd){.fd = ls_mix, .events = POLLIN};  i_mix = nfds++;
        p[nfds] = (struct pollfd){.fd = ls_pull, .events = POLLIN}; i_pull = nfds++;
        if (client >= 0 && (relay || ring_n < (size_t)(lead_on ? RING_HIGH_STEAM : RING_HIGH))) {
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
        int dialling = __atomic_load_n(&phone.state, __ATOMIC_ACQUIRE) != 0;   /* its answer has no fd here */
        poll(p, (nfds_t)nfds, dialling ? 20 : streaming ? 500 : client >= 0 ? 1000 : -1);

        if (p[i_push].revents & POLLIN) {
            int c = accept4(ls_push, NULL, NULL, SOCK_CLOEXEC);
            if (c >= 0) {
                if (client >= 0) close(client);
                client = c;
                i_cli = -1; /* poll result belongs to previous producer */
                ring_clear();                 /* new producer (or a seek) starts fresh */
                skip_bytes = 0;
                started = 0;                  /* and rebuilds the 60 ms lead first */
                phone_have = 0;
                phone_ok = !peer_is(c, "xreal_miniplay");
                relay = relayed = phone_route(c);
                lead_reset(is_steam(c));
                if (lead_on) { lead_link(link_is_cable()); say("steam link cable / reserve ms", lead_base == LEAD_MIN, (long)(lead_floor * 1000 / BPS)); }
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
            int n = relay ? phone_forward(client) : ring_fill(client);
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
            if (serve_pull(pulls[i], want, i == newest, relay ? -1 : client, &started, &underrun_bytes) != 0) {
                close(pulls[i]);
                pulls[i] = -1;
                say("pull write failed", i, errno);
            }
        }
        int64_t now = now_us();
        if (client >= 0 && !relay) {
            static int64_t trim_at;
            if (now >= trim_at) { trim_at = now + 250000; trim_socket(client); }
        }
        int mixing = 0;
        for (int i = 0; i < MAX_MIX; i++) if (mix_chans[i].fd >= 0 || mix_chans[i].n) mixing = 1;
        int here = client >= 0 && !relay;   /* a producer for the glasses */
        if (here || ring_n) last_player = now;
        if (mixing) last_mix = now;
        int need = here || ring_n || mixing;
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
                say("stream started", here, mixing);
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
