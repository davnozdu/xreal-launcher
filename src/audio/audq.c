/* Tiny aarch64 probe for XREAL audio_service via /lib/libaudio.so (getters + PA/mode controls). */
typedef long i64;

static i64 sys3(i64 n, i64 a, i64 b, i64 c) {
    register i64 x8 asm("x8") = n;
    register i64 x0 asm("x0") = a;
    register i64 x1 asm("x1") = b;
    register i64 x2 asm("x2") = c;
    asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}
static void wr(const char *s, i64 n) { sys3(64, 1, (i64)s, n); }
static i64 slen(const char *s) { i64 n = 0; while (s[n]) n++; return n; }
static void ps(const char *s) { wr(s, slen(s)); }
static void pn(i64 v) {
    char b[24]; int i = 24;
    int neg = v < 0; unsigned long u = neg ? (unsigned long)(-v) : (unsigned long)v;
    if (!v) { ps("0"); return; }
    while (u) { b[--i] = '0' + (u % 10); u /= 10; }
    if (neg) b[--i] = '-';
    wr(b + i, 24 - i);
}
static void pkv(const char *k, i64 r, i64 v) {
    ps(k); ps(": ret="); pn(r); ps(" val="); pn(v); ps("\n");
}

extern int NRAudioCreateIpcClient(void);
extern int NRAudioGetCurrentMode(int *);
extern int NRAudioGetDefaultMode(int *);
extern int NRAudioGetPickMode(int *);
extern int NRAudioGetAlgorithm(int *);
extern int NRAudioGetPAEnable(int, int *);
extern int NRAudioGetPAForceSilent(int, int *);
extern int NRAudioGetPAForceSound(int, int *);
extern int NRAudioGetHostForceSilent(int, int *);
extern int NRAudioGetVolumePercentage(int *);
extern int NRAudioGetVolumeThousandth(int *);
extern int NRAudioGetDpVolumnValue(int *);
extern int NRAudioGetError(int *);
extern int NRAudioSetCurrentMode(int);
extern int NRAudioSetDefaultMode(int);
extern int NRAudioSetPAEnable(int, int);
extern int NRAudioSetPAForceSilent(int, int);
extern int NRAudioSetPAForceSound(int, int);
extern int NRAudioSetVolumePercentage(int);
extern int NRAudioSetHostForceSilent(int);
extern int NRAudioPlayWavFile(const char *);

static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static int atoi_(const char *s) { int v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); return v; }

void probe_main(i64 argc, char **argv) {
    int v = 0, r = 0;
    r = NRAudioCreateIpcClient();
    ps("CreateIpcClient: "); pn(r); ps("\n");

    const char *cmd = argc > 1 ? argv[1] : "q";

    if (streq(cmd, "q")) {
        v = -1; r = NRAudioGetCurrentMode(&v);     pkv("CurrentMode", r, v);
        v = -1; r = NRAudioGetDefaultMode(&v);     pkv("DefaultMode", r, v);
        v = -1; r = NRAudioGetPickMode(&v);        pkv("PickMode", r, v);
        v = -1; r = NRAudioGetAlgorithm(&v);       pkv("Algorithm", r, v);
        for (int ch = 0; ch < 2; ch++) {
            v = -1; r = NRAudioGetPAEnable(ch, &v);      pkv(ch ? "PAEnable[R]" : "PAEnable[L]", r, v);
            v = -1; r = NRAudioGetPAForceSilent(ch, &v); pkv(ch ? "PAForceSilent[R]" : "PAForceSilent[L]", r, v);
            v = -1; r = NRAudioGetPAForceSound(ch, &v);  pkv(ch ? "PAForceSound[R]" : "PAForceSound[L]", r, v);
        }
        v = -1; r = NRAudioGetVolumePercentage(&v); pkv("VolumePct", r, v);
        v = -1; r = NRAudioGetVolumeThousandth(&v); pkv("VolumeThousandth", r, v);
        v = -1; r = NRAudioGetDpVolumnValue(&v);   pkv("DpVolume", r, v);
        v = -1; r = NRAudioGetHostForceSilent(0, &v); pkv("HostForceSilent", r, v);
        v = -1; r = NRAudioGetError(&v);           pkv("Error", r, v);
    } else if (streq(cmd, "mode")) {
        int m = argc > 2 ? atoi_(argv[2]) : 0;
        r = NRAudioSetCurrentMode(m); ps("SetCurrentMode("); pn(m); ps(") ret="); pn(r); ps("\n");
        v = -1; r = NRAudioGetCurrentMode(&v); pkv("CurrentMode now", r, v);
    } else if (streq(cmd, "pasound")) {
        for (int ch = 0; ch < 2; ch++) {
            r = NRAudioSetPAEnable(ch, 1);     ps("SetPAEnable("); pn(ch); ps(") ret="); pn(r); ps("\n");
            r = NRAudioSetPAForceSound(ch, 1); ps("SetPAForceSound("); pn(ch); ps(") ret="); pn(r); ps("\n");
        }
    } else if (streq(cmd, "paon")) {
        for (int ch = 0; ch < 2; ch++) {
            r = NRAudioSetPAForceSilent(ch, 0); ps("SetPAForceSilent("); pn(ch); ps(",0) ret="); pn(r); ps("\n");
            r = NRAudioSetPAEnable(ch, 1);      ps("SetPAEnable("); pn(ch); ps(",1) ret="); pn(r); ps("\n");
            r = NRAudioSetPAForceSound(ch, 1);  ps("SetPAForceSound("); pn(ch); ps(",1) ret="); pn(r); ps("\n");
        }
    } else if (streq(cmd, "pasilent")) {
        for (int ch = 0; ch < 2; ch++) {
            r = NRAudioSetPAForceSilent(ch, 1); ps("SetPAForceSilent("); pn(ch); ps(") ret="); pn(r); ps("\n");
        }
    } else if (streq(cmd, "hostsilent")) {
        int m = argc > 2 ? atoi_(argv[2]) : 1;
        r = NRAudioSetHostForceSilent(m); ps("SetHostForceSilent("); pn(m); ps(") ret="); pn(r); ps("\n");
    } else if (streq(cmd, "wav")) {
        const char *path = argc > 2 ? argv[2] : "/usrdata/pilot/resource/audio/space_mode_switch.wav";
        r = NRAudioPlayWavFile(path); ps("PlayWavFile ret="); pn(r); ps(" "); ps(path); ps("\n");
    } else if (streq(cmd, "vol")) {
        int m = argc > 2 ? atoi_(argv[2]) : 100;
        r = NRAudioSetVolumePercentage(m); ps("SetVolumePercentage("); pn(m); ps(") ret="); pn(r); ps("\n");
    } else {
        ps("usage: audq [q|mode N|pasound|pasilent|hostsilent N|vol N]\n");
    }
    sys3(93, 0, 0, 0);
    for (;;) { }
}

__asm__(
    ".globl _start\n"
    "_start:\n"
    "  mov x29, #0\n"
    "  mov x30, #0\n"
    "  ldr x0, [sp]\n"
    "  add x1, sp, #8\n"
    "  b probe_main\n"
);
