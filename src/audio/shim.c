/* xreal_audio_shim.so - LD_PRELOAD for audio_service: turns its WAV player into a stream sink.
 *
 * audio_service plays a WAV file by reading it in ~60 ms steps while it plays. For the files
 * of the live stream (/tmp/xreal-live*.wav, written in real time by xreal_audiod) a read at
 * the end of the file waits up to 40 ms for more data and then returns SILENCE without moving
 * the file position, instead of EOF (EOF made audio_service loop its last chunk forever).
 * audio_service never blocks, so its mixer keeps running (host/phone USB audio stays alive)
 * whether xreal_audiod writes or not. Data already played is punched out of the tmpfs file,
 * so the endless stream does not use up RAM. /tmp/xreal-live.eof lets a stream end normally.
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
#define SYS_fallocate 47
#define SYS_openat 56
#define SYS_close 57
#define SYS_lseek 62
#define SYS_read 63
#define SYS_readlinkat 78
#define SYS_newfstatat 79
#define SYS_nanosleep 101
#define AT_FDCWD -100
#define O_RDWR 2
#define FALLOC_FL_KEEP_SIZE 1
#define FALLOC_FL_PUNCH_HOLE 2

static const char PREFIX[] = "/tmp/xreal-live";

static int is_live(int fd, char *path, int cap) {
    char proc[32] = "/proc/self/fd/";
    int i = 14, n = fd, digits[12], k = 0;
    if (fd < 0) return 0;
    do { digits[k++] = n % 10; n /= 10; } while (n && k < 11);
    while (k) proc[i++] = (char)('0' + digits[--k]);
    proc[i] = 0;
    i64 len = sc6(SYS_readlinkat, AT_FDCWD, (i64)proc, (i64)path, cap - 1, 0, 0);
    if (len < (i64)(sizeof(PREFIX) - 1)) return 0;
    path[len] = 0;
    for (i = 0; PREFIX[i]; i++) if (path[i] != PREFIX[i]) return 0;
    return 1;
}

/* xreal_audiod asks to drop what is behind when audio_service has fallen behind:
 * /tmp/xreal-live.skip holds a file offset; reads below it jump there. */
static i64 skip_offset(void) {
    char buf[24];
    i64 fd = sc6(SYS_openat, AT_FDCWD, (i64)"/tmp/xreal-live.skip", 0 /* O_RDONLY */, 0, 0, 0);
    if (fd < 0) return 0;
    i64 n = sc6(SYS_read, fd, (i64)buf, sizeof(buf) - 1, 0, 0, 0);
    sc6(SYS_close, fd, 0, 0, 0, 0, 0);
    i64 v = 0;
    for (i64 i = 0; i < n && buf[i] >= '0' && buf[i] <= '9'; i++) v = v * 10 + (buf[i] - '0');
    return v;
}

static int eof_requested(void) {
    char st[128];
    return sc6(SYS_newfstatat, AT_FDCWD, (i64)"/tmp/xreal-live.eof", (i64)st, 0, 0, 0) == 0;
}

static void nap_ms(int ms) {
    i64 ts[2] = {0, (i64)ms * 1000000};
    sc6(SYS_nanosleep, (i64)ts, 0, 0, 0, 0, 0);
}

/* release the tmpfs pages already played (keeps the last 512 KB) */
static void punch(const char *path, i64 pos) {
    static i64 punched;
    static char last[96];
    int same = 1;
    for (int i = 0; i < 95 && (path[i] || last[i]); i++) if (path[i] != last[i]) { same = 0; break; }
    if (!same) {
        punched = 0;
        int i = 0;
        for (; path[i] && i < 95; i++) last[i] = path[i];
        last[i] = 0;
    }
    i64 upto = (pos - 512 * 1024) & ~4095L;
    if (upto - punched < 1024 * 1024) return;
    i64 fd = sc6(SYS_openat, AT_FDCWD, (i64)path, O_RDWR, 0, 0, 0);
    if (fd < 0) return;
    if (sc6(SYS_fallocate, fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, punched, upto - punched, 0, 0) == 0)
        punched = upto;
    sc6(SYS_close, fd, 0, 0, 0, 0, 0);
}

__attribute__((visibility("default"))) i64 read(int fd, void *buf, u64 count) {
    if (count >= 4096) {                      /* audio chunk reads: honour a skip request */
        char lp[96];
        if (is_live(fd, lp, sizeof(lp))) {
            i64 want = skip_offset(), pos = sc6(SYS_lseek, fd, 0, 1, 0, 0, 0);
            if (want > pos && pos >= 44) sc6(SYS_lseek, fd, want, 0, 0, 0, 0);
        }
    }
    i64 r = sc6(SYS_read, fd, (i64)buf, (i64)count, 0, 0, 0);
    if (r != 0 || count == 0) {
        if (r >= 4096) {                /* audio chunk sized reads only: cheap filter */
            char path[96];
            if (is_live(fd, path, sizeof(path))) punch(path, sc6(SYS_lseek, fd, 0, 1, 0, 0, 0));
        }
        return r;
    }
    char path[96];
    if (!is_live(fd, path, sizeof(path))) return 0;
    /* end of the live file: wait briefly for the writer, then hand out silence */
    if (eof_requested()) return 0;
    for (int waited = 0; waited < 40; waited += 3) {
        nap_ms(3);
        r = sc6(SYS_read, fd, (i64)buf, (i64)count, 0, 0, 0);
        if (r != 0) return r;
    }
    u64 n = count > 32768 ? 32768 : count;       /* ~85 ms of silence, position unchanged */
    n &= ~7UL;
    if (!n) n = count;
    for (u64 i = 0; i < n; i++) ((char *)buf)[i] = 0;
    return (i64)n;
}
