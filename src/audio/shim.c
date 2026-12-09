/* xreal_audio_shim.so - LD_PRELOAD for audio_service: a PCM sink with no file behind it.
 *
 * The firmware plays audio only through NRAudioPlayWavFile(path) -> libaudio.so, which
 * opens the path, parses a WAV header and then reads PCM in ~60 ms steps. There is no
 * ALSA playback device in the system (the only card is the UAC1 gadget), so a path is the
 * only handle the vendor stack accepts.
 *
 * This shim accepts the handle but has no file behind it:
 *   open("/tmp/xreal-live*.wav") -> an anonymous memfd (no inode, no tmpfs, no pages,
 *                                   never written) plus a connection to xreal_audiod's
 *                                   pull socket;
 *   read()                       -> the 44-byte WAV header from a constant, then PCM asked
 *                                   from xreal_audiod on demand; silence if it has nothing,
 *                                   because audio_service must never block;
 *   lseek()                      -> the virtual position of that stream.
 *
 * Nothing lands in /tmp, there are no punch-holes and no declared-size bookkeeping:
 * the reader pulls, so the writer cannot run ahead or drift behind - there is no pacing.
 *
 * Freestanding: raw syscalls only, no libc calls, so it cannot disturb audio_service. */
typedef long i64;
typedef unsigned long u64;

static inline i64 sc6(i64 n, i64 a, i64 b, i64 c, i64 d, i64 e, i64 f) {
    register i64 x8 __asm__("x8") = n;
    register i64 x0 __asm__("x0") = a;
    register i64 x1 __asm__("x1") = b;
    register i64 x2 __asm__("x2") = c;
    register i64 x3 __asm__("x3") = d;
    register i64 x4 __asm__("x4") = e;
    register i64 x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}
static inline i64 sc3(i64 n, i64 a, i64 b, i64 c) { return sc6(n, a, b, c, 0, 0, 0); }

#define SYS_ppoll     73
#define SYS_read      63
#define SYS_write     64
#define SYS_close     57
#define SYS_lseek     62
#define SYS_openat    56
#define SYS_socket    198
#define SYS_connect   203
#define SYS_memfd     279
#define SYS_ftruncate 46

#define AF_UNIX  1
#define AT_FDCWD -100

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define PULL_PATH   "/tmp/xreal-audiod.pull.sock"
#define LIVE_PREFIX "/tmp/xreal-live"
#define DECLARED    0x7FFF0000u      /* what the header claims: ~93 min of PCM */
#define RATE        48000
#define FRAME       8                /* stereo s32le */
#define MAX_CTX     4

/* /tmp/xreal-shim.log: one line per hook, so a silent stream can be traced without a
 * debugger on the device. touch /tmp/xreal-shim.on to enable */
static i64 dbg_fd = -1;
static void dbg(const char *tag, const char *path) {
    if (dbg_fd == -1) {
        char on[32];
        i64 fd = sc3(SYS_openat, AT_FDCWD, (i64)"/tmp/xreal-shim.on", 0);
        if (fd < 0) { dbg_fd = -2; return; }
        sc3(SYS_close, fd, 0, 0);
        dbg_fd = sc6(SYS_openat, AT_FDCWD, (i64)"/tmp/xreal-shim.log", 0x441 /* O_WRONLY|O_CREAT|O_APPEND */, 0644, 0, 0);
        if (dbg_fd < 0) { dbg_fd = -2; return; }
    }
    if (dbg_fd < 0) return;
    char line[160];
    int n = 0;
    for (; tag[n] && n < 60; n++) line[n] = tag[n];
    if (path) {
        line[n++] = ' ';
        for (int i = 0; path[i] && n < 158; i++) line[n++] = path[i];
    }
    line[n++] = '\n';
    sc3(SYS_write, dbg_fd, (i64)line, n);
}

#define SYS_readlinkat 78
#ifndef SYS_pread64
#define SYS_pread64 67
#endif

static int dbg_fd_v = -1;
static void dbgn(const char *tag, long long v) {
    char b[24];
    int n = 0, neg = v < 0;
    unsigned long long u = neg ? (unsigned long long)(-v) : (unsigned long long)v;
    do { b[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    char out[48];
    int k = 0;
    for (; tag[k]; k++) out[k] = tag[k];
    out[k++] = ' ';
    if (neg) out[k++] = '-';
    while (n) out[k++] = b[--n];
    out[k] = 0;
    dbg_fd_v = 1;
    dbg(out, 0);
}


struct sockaddr_un_ { unsigned short family; char path[108]; };

struct ctx {
    int used;
    int fd;      /* the memfd handed to libaudio */
    int sock;    /* pull connection to xreal_audiod, -1 if it is not running */
    i64 pos;     /* virtual read position */
};
static struct ctx ctxs[MAX_CTX];

static const unsigned char HEADER[44] = {
    'R','I','F','F', (unsigned char)((DECLARED + 36) & 0xff), (unsigned char)(((DECLARED + 36) >> 8) & 0xff),
    (unsigned char)(((DECLARED + 36) >> 16) & 0xff), (unsigned char)(((DECLARED + 36) >> 24) & 0xff),
    'W','A','V','E','f','m','t',' ', 16,0,0,0, 1,0, 2,0,
    (unsigned char)(RATE & 0xff), (unsigned char)((RATE >> 8) & 0xff),
    (unsigned char)((RATE >> 16) & 0xff), (unsigned char)((RATE >> 24) & 0xff),
    (unsigned char)((RATE * FRAME) & 0xff), (unsigned char)(((RATE * FRAME) >> 8) & 0xff),
    (unsigned char)(((RATE * FRAME) >> 16) & 0xff), (unsigned char)(((RATE * FRAME) >> 24) & 0xff),
    (unsigned char)FRAME, 0, 32, 0,
    'd','a','t','a',
    (unsigned char)(DECLARED & 0xff), (unsigned char)((DECLARED >> 8) & 0xff),
    (unsigned char)((DECLARED >> 16) & 0xff), (unsigned char)((DECLARED >> 24) & 0xff),
};

static int starts_with(const char *s, const char *p) {
    int i = 0;
    for (; p[i]; i++) if (s[i] != p[i]) return 0;
    return 1;
}

static int pull_connect(void);

static struct ctx *ctx_of(int fd) {
    for (int i = 0; i < MAX_CTX; i++) if (ctxs[i].used && ctxs[i].fd == fd) return &ctxs[i];
    /* The vendor opens this file through a path we cannot intercept (not libc's open),
     * so recognise the stream by the descriptor itself: /proc/self/fd/N -> /tmp/xreal-live*.
     * From then on reads are served from xreal_audiod and lseeks are virtual. */
    char proc[32] = "/proc/self/fd/";
    int i = 14, n = fd, digits[12], k = 0;
    if (fd < 0) return 0;
    do { digits[k++] = n % 10; n /= 10; } while (n && k < 11);
    while (k) proc[i++] = (char)('0' + digits[--k]);
    proc[i] = 0;
    char target[96];
    i64 len = sc6(SYS_readlinkat, AT_FDCWD, (i64)proc, (i64)target, sizeof(target) - 1, 0, 0);
    if (len < (i64)(sizeof(LIVE_PREFIX) - 1)) return 0;
    target[len] = 0;
    if (!starts_with(target, LIVE_PREFIX)) return 0;
    for (int s = 0; s < MAX_CTX; s++) {
        if (!ctxs[s].used) {
            ctxs[s].used = 1;
            ctxs[s].fd = fd;
            ctxs[s].sock = pull_connect();
            ctxs[s].pos = sc3(SYS_lseek, fd, 0, SEEK_CUR);
            if (ctxs[s].pos < 0) ctxs[s].pos = 0;
            dbg("adopted-fd", target);
            return &ctxs[s];
        }
    }
    return 0;
}

static int pull_connect(void) {
    i64 s = sc3(SYS_socket, AF_UNIX, 1 /* SOCK_STREAM */, 0);
    if (s < 0) return -1;
    struct sockaddr_un_ addr;
    addr.family = AF_UNIX;
    int i = 0;
    for (; PULL_PATH[i] && i < 107; i++) addr.path[i] = PULL_PATH[i];
    for (; i < 108; i++) addr.path[i] = 0;
    if (sc3(SYS_connect, s, (i64)&addr, sizeof(addr)) != 0) {
        sc3(SYS_close, s, 0, 0);
        return -1;
    }
    return (int)s;
}

static int open_live(void) {
    i64 m = sc3(SYS_memfd, (i64)"xreal-live", 0, 0);
    if (m < 0) return -1;
    sc3(SYS_ftruncate, m, (i64)DECLARED, 0);   /* sparse; we never write to it, reads are served below */
    int sock = pull_connect();
    for (int i = 0; i < MAX_CTX; i++) {
        if (!ctxs[i].used) {
            ctxs[i].used = 1;
            ctxs[i].fd = (int)m;
            ctxs[i].sock = sock;
            ctxs[i].pos = 0;
            return (int)m;
        }
    }
    sc3(SYS_close, m, 0, 0);
    if (sock >= 0) sc3(SYS_close, sock, 0, 0);
    return -1;
}

/* ask xreal_audiod for n bytes of PCM; 0 when it has nothing (silence follows) */
static i64 pull_read(struct ctx *c, unsigned char *buf, i64 n) {
    if (c->sock < 0) c->sock = pull_connect();   /* the daemon may have been restarting */
    if (c->sock < 0) return 0;
    unsigned char req[4];
    u64 want = (u64)n;
    req[0] = (unsigned char)(want & 0xff);
    req[1] = (unsigned char)((want >> 8) & 0xff);
    req[2] = (unsigned char)((want >> 16) & 0xff);
    req[3] = (unsigned char)((want >> 24) & 0xff);
    if (sc3(SYS_write, c->sock, (i64)req, 4) != 4) { sc3(SYS_close, c->sock, 0, 0); c->sock = -1; return 0; }
    i64 got = 0;
    for (int tries = 0; got < (i64)want && tries < 4; tries++) {
        struct { int fd; short events; short revents; } p = {c->sock, 1 /* POLLIN */, 0};
        i64 ts[2] = {0, 10 * 1000000};          /* 10 ms per wait, 40 ms in total */
        if (sc3(SYS_ppoll, (i64)&p, 1, (i64)ts) <= 0) continue;
        i64 k = sc3(SYS_read, c->sock, (i64)(buf + got), (i64)want - got);
        if (k <= 0) { sc3(SYS_close, c->sock, 0, 0); c->sock = -1; break; }
        got += k;
    }
    return got;
}

static i64 serve_ctx(struct ctx *c, void *buf, u64 count) {
    static int rc_cnt;
    if (rc_cnt < 40) { dbgn("req", (long long)count); rc_cnt++; }
    i64 want = (i64)count, done = 0;
    unsigned char *out = (unsigned char *)buf;
    if (c->pos < 44) {                       /* the WAV header the vendor parser expects */
        i64 h = 44 - c->pos;
        if (h > want) h = want;
        for (i64 i = 0; i < h; i++) out[i] = HEADER[c->pos + i];
        c->pos += h;
        done = h;
    }
    if (done < want) {
        i64 got = pull_read(c, out + done, want - done);
        if (got > 0) done += got;
    }
    if (done < want) {                      /* nothing from the daemon: silence, never a stall */
        for (i64 i = done; i < want; i++) out[i] = 0;
        done = want;
    }
    c->pos += done;
    return done;
}

__attribute__((visibility("default"))) i64 read(int fd, void *buf, u64 count) {
    struct ctx *c = ctx_of(fd);
    if (!c) { static int n1; if (n1 < 3) { dbg("read-not-ours", 0); n1++; } return sc3(SYS_read, fd, (i64)buf, (i64)count); }
    { static int n2; if (n2 < 3) { dbg("read-ours", 0); n2++; } }
    return serve_ctx(c, buf, count);
}

/* libaudio streams the file with pread, not read: without this it reads the 44-byte
 * header stub once and stops */
__attribute__((visibility("default"))) i64 pread(int fd, void *buf, u64 count, i64 off) {
    struct ctx *c = ctx_of(fd);
    if (!c) return sc6(SYS_pread64, fd, (i64)buf, (i64)count, off, 0, 0);
    { static int n4; if (n4 < 3) { dbg("pread-ours", 0); n4++; } }
    if (off >= 0) c->pos = off;
    return serve_ctx(c, buf, count);
}

__attribute__((visibility("default"))) i64 pread64(int fd, void *buf, u64 count, i64 off) {
    return pread(fd, buf, count, off);
}

__attribute__((visibility("default"))) i64 lseek(int fd, i64 off, int whence) {
    struct ctx *c = ctx_of(fd);
    if (!c) { static int n3; if (n3 < 3) { dbg("lseek-not-ours", 0); n3++; } return sc3(SYS_lseek, fd, off, whence); }
    i64 base = whence == SEEK_SET ? 0 : (whence == SEEK_CUR ? c->pos : (i64)DECLARED + 44);
    if (base + off < 0) return -1;
    c->pos = base + off;
    return c->pos;
}

/* same for the 64-bit aliases: libaudio is built with _FILE_OFFSET_BITS=64 */
__attribute__((visibility("default"))) i64 lseek64(int fd, i64 off, int whence) {
    return lseek(fd, off, whence);
}

__attribute__((visibility("default"))) int close(int fd) {
    struct ctx *c = ctx_of(fd);
    if (c) {
        if (c->sock >= 0) sc3(SYS_close, c->sock, 0, 0);
        c->used = 0;
        c->sock = -1;
    }
    return (int)sc3(SYS_close, fd, 0, 0);
}

static int open_maybe_live(const char *path) {
    if (!path || !starts_with(path, LIVE_PREFIX)) return -2;
    dbg("live-path", path);
    int r = open_live();
    if (r < 0) dbg("live-open-failed", 0);
    return r;
}

__attribute__((visibility("default"))) int open(const char *path, int flags, ...) {
    int r = open_maybe_live(path);
    if (r != -2) return r;
    return (int)sc6(SYS_openat, AT_FDCWD, (i64)path, flags, 0644, 0, 0);
}

__attribute__((visibility("default"))) int openat(int dfd, const char *path, int flags, ...) {
    int r = open_maybe_live(path);
    if (r != -2) return r;
    return (int)sc6(SYS_openat, dfd, (i64)path, flags, 0644, 0, 0);
}

/* glibc with _FILE_OFFSET_BITS=64 (what libaudio is built with) calls open64/openat64,
 * and those are separate PLT entries: without them libaudio's open of the live path just
 * failed with -1 and nothing was played. */
__attribute__((visibility("default"))) int open64(const char *path, int flags, ...) {
    int r = open_maybe_live(path);
    if (r != -2) return r;
    return (int)sc6(SYS_openat, AT_FDCWD, (i64)path, flags, 0644, 0, 0);
}

__attribute__((visibility("default"))) int openat64(int dfd, const char *path, int flags, ...) {
    int r = open_maybe_live(path);
    if (r != -2) return r;
    return (int)sc6(SYS_openat, dfd, (i64)path, flags, 0644, 0, 0);
}
