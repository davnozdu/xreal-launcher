/* gdchook - LD_PRELOAD for Pilot: record how it drives libdisplayservice's GDC
 * path (NRDisplayConfigService / NRGdcInit / NRGdcProcess* / NRDpGetFrame).
 * Pilot's flinger resolves these with dlsym, so we interpose dlsym and hand
 * back logging wrappers that call the real functions unchanged.
 * Output: /usrdata/opt/var/gdchook.log + gdc_e<eye>_<warp|mesh|weight>.bin */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define DIR "/usrdata/opt/var/"

typedef void *(*dlsym_t)(void *, const char *);
static dlsym_t real_dlsym;

static void logf_(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    int fd = open(DIR "gdchook.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) { if (n > 0) (void)!write(fd, buf, n > (int)sizeof(buf) ? (int)sizeof(buf) : n); close(fd); }
}

static void hexdump(const char *tag, const void *p, int len) {
    const uint8_t *b = p;
    char line[200];
    for (int o = 0; o < len; o += 16) {
        int k = snprintf(line, sizeof(line), "%s +%03x:", tag, o);
        for (int i = 0; i < 16 && o + i < len; i++) k += snprintf(line + k, sizeof(line) - k, " %02x", b[o + i]);
        logf_("%s\n", line);
    }
}

static uint64_t u64at(const void *p, int off) { uint64_t v; memcpy(&v, (const uint8_t *)p + off, 8); return v; }
static uint32_t u32at(const void *p, int off) { uint32_t v; memcpy(&v, (const uint8_t *)p + off, 4); return v; }

static void *(*map_fb)(uint64_t, uint32_t);
static int (*unmap_fb)(void *, uint32_t);

static void dump_phys(const char *name, uint64_t pa, uint32_t sz) {
    if (!pa || !sz || sz > (32u << 20) || !map_fb) { logf_("  skip dump %s pa=%llx sz=%u\n", name, (unsigned long long)pa, sz); return; }
    void *v = map_fb(pa, sz);
    if (!v || v == (void *)-1) { logf_("  map failed %s\n", name); return; }
    char path[128];
    snprintf(path, sizeof(path), DIR "%s.bin", name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { (void)!write(fd, v, sz); close(fd); }
    logf_("  dumped %s pa=%llx sz=%u\n", name, (unsigned long long)pa, sz);
    if (unmap_fb) unmap_fb(v, sz);
}

static int (*r_config)(const void *);
static int (*r_gdcinit)(const void *);
static int (*r_gdcproc)(const void *, int);
static int (*r_gdcproc_busy)(const void *, int);
static int (*r_getframe)(void *, int);
static int (*r_irq)(int);

static int w_config(const void *cfg) {
    logf_("NRDisplayConfigService(%p)\n", cfg);
    if (cfg) hexdump("  cfg", cfg, 16);
    int rc = r_config(cfg);
    logf_("  -> %d\n", rc);
    return rc;
}

static int w_irq(int on) {
    int rc = r_irq(on);
    logf_("NRDpSetDataInterruptEnable(%d) -> %d\n", on, rc);
    return rc;
}

static int w_gdcinit(const void *p) {
    int eye = p ? (int)u32at(p, 0) : -1;
    logf_("NRGdcInit eye=%d\n", eye);
    if (p) {
        hexdump("  init", p, 0x45);
        char n[32];
        snprintf(n, sizeof(n), "gdc_e%d_warp", eye); dump_phys(n, u64at(p, 0x21), u32at(p, 0x29));
        snprintf(n, sizeof(n), "gdc_e%d_mesh", eye); dump_phys(n, u64at(p, 0x2d), u32at(p, 0x35));
        snprintf(n, sizeof(n), "gdc_e%d_weight", eye); dump_phys(n, u64at(p, 0x39), u32at(p, 0x41));
    }
    {
        uint8_t *base = (uint8_t *)r_gdcinit - 0xc968;
        uint8_t *ctx = **(uint8_t ***)(base + 0x30fd8);
        if (ctx) hexdump("  ctx11c0", ctx + 0x11c0, 0x40);
        if (ctx) hexdump("  ctx1180", ctx + 0x1180, 0x10);
    }
    int rc = r_gdcinit(p);
    logf_("  -> %d\n", rc);
    return rc;
}

static int proc_count[2], proc_reset_count;
static void log_proc(const char *fn, const void *p, int reset) {
    int eye = p ? (int)u32at(p, 0) & 1 : 0;
    if (reset) proc_reset_count++;
    if (proc_count[eye]++ < 4 || (reset && proc_reset_count < 20)) {
        logf_("%s eye=%d reset=%d n=%d\n", fn, eye, reset, proc_count[eye]);
        if (p) hexdump("  proc", p, 0xf1);
        if (p && proc_count[eye] == 1) {
            char n[32];
            snprintf(n, sizeof(n), "gdc_e%d_procmesh", eye);
            /* mesh size unknown here: take the NRGdcInit-sized one if any */
            dump_phys(n, u64at(p, 0xb9), 0);
        }
    }
}

static int pdump_n;
static int w_gdcproc(const void *p, int reset) {
    log_proc("NRGdcProcess", p, reset & 0xff);
    int rc = r_gdcproc(p, reset);
    if (++pdump_n == 12) { /* both eyes processed a few real frames */
        uint8_t *base = (uint8_t *)r_gdcinit - 0xc968;
        int fd = open(DIR "gdc_params_pilot.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { (void)!write(fd, base + 0x318a0, 2 * 0x270); close(fd); }
        fd = open(DIR "gdc_global_pilot.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { (void)!write(fd, base + 0x31690, 0x800); close(fd); }
        logf_("param blocks dumped\n");
    }
    return rc;
}
static int w_gdcproc_busy(const void *p, int reset) {
    log_proc("NRGdcProcessDiscardOnBusy", p, reset & 0xff);
    return r_gdcproc_busy(p, reset);
}

static int getframe_n;
static int w_getframe(void *f, int tmo) {
    int rc = r_getframe(f, tmo);
    if (getframe_n++ < 3) {
        logf_("NRDpGetFrame(tmo=%d) -> %d\n", tmo, rc);
        if (rc == 0) hexdump("  frame", f, 0xc0);
    }
    return rc;
}


/* generic integer/pointer-argument loggers (x0..x3 forwarded unchanged) */
typedef long (*gen4_t)(long, long, long, long, long, long, long, long);
static void dump_arg(const char *fn, int i, long a) {
    if ((unsigned long)a > 0x7f00000000UL && (unsigned long)a < 0x8000000000UL) {
        char t[96]; snprintf(t, sizeof t, "  %s a%d", fn, i); hexdump(t, (const void *)a, strstr(fn, "Pipeline") ? 0xa0 : 32);
    }
}
static gen4_t r_g0;
static long w_g0(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDisplaySetCurrentResolution(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDisplaySetCurrentResolution", 0, a); dump_arg("NRDisplaySetCurrentResolution", 1, b);
    long rc = r_g0(a, b, c, d, e, f, g, h);
    logf_("  NRDisplaySetCurrentResolution -> %ld\n", rc);
    dump_arg("NRDisplaySetCurrentResolution", 0, a); dump_arg("NRDisplaySetCurrentResolution", 1, b);
    return rc;
}
static gen4_t r_g1;
static long w_g1(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDisplaySetPipelineInfo(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDisplaySetPipelineInfo", 0, a); dump_arg("NRDisplaySetPipelineInfo", 1, b);
    long rc = r_g1(a, b, c, d, e, f, g, h);
    logf_("  NRDisplaySetPipelineInfo -> %ld\n", rc);
    dump_arg("NRDisplaySetPipelineInfo", 0, a); dump_arg("NRDisplaySetPipelineInfo", 1, b);
    return rc;
}
static gen4_t r_g2;
static long w_g2(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRVsyncStart(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRVsyncStart", 0, a); dump_arg("NRVsyncStart", 1, b);
    long rc = r_g2(a, b, c, d, e, f, g, h);
    logf_("  NRVsyncStart -> %ld\n", rc);
    dump_arg("NRVsyncStart", 0, a); dump_arg("NRVsyncStart", 1, b);
    return rc;
}
static gen4_t r_g3;
static long w_g3(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRVsyncStop(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRVsyncStop", 0, a); dump_arg("NRVsyncStop", 1, b);
    long rc = r_g3(a, b, c, d, e, f, g, h);
    logf_("  NRVsyncStop -> %ld\n", rc);
    dump_arg("NRVsyncStop", 0, a); dump_arg("NRVsyncStop", 1, b);
    return rc;
}
static gen4_t r_g4;
static long w_g4(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRVsyncSetCallback(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRVsyncSetCallback", 0, a); dump_arg("NRVsyncSetCallback", 1, b);
    long rc = r_g4(a, b, c, d, e, f, g, h);
    logf_("  NRVsyncSetCallback -> %ld\n", rc);
    dump_arg("NRVsyncSetCallback", 0, a); dump_arg("NRVsyncSetCallback", 1, b);
    return rc;
}
static gen4_t r_g5;
static long w_g5(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDisplaySetCallbackEnable(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDisplaySetCallbackEnable", 0, a); dump_arg("NRDisplaySetCallbackEnable", 1, b);
    long rc = r_g5(a, b, c, d, e, f, g, h);
    logf_("  NRDisplaySetCallbackEnable -> %ld\n", rc);
    dump_arg("NRDisplaySetCallbackEnable", 0, a); dump_arg("NRDisplaySetCallbackEnable", 1, b);
    return rc;
}
static gen4_t r_g6;
static long w_g6(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDisplaySetCallback(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDisplaySetCallback", 0, a); dump_arg("NRDisplaySetCallback", 1, b);
    long rc = r_g6(a, b, c, d, e, f, g, h);
    logf_("  NRDisplaySetCallback -> %ld\n", rc);
    dump_arg("NRDisplaySetCallback", 0, a); dump_arg("NRDisplaySetCallback", 1, b);
    return rc;
}
static gen4_t r_g7;
static long w_g7(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDisplayStartOSDRender(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDisplayStartOSDRender", 0, a); dump_arg("NRDisplayStartOSDRender", 1, b);
    long rc = r_g7(a, b, c, d, e, f, g, h);
    logf_("  NRDisplayStartOSDRender -> %ld\n", rc);
    dump_arg("NRDisplayStartOSDRender", 0, a); dump_arg("NRDisplayStartOSDRender", 1, b);
    return rc;
}
static gen4_t r_g8;
static long w_g8(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDisplayStopOSDRender(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDisplayStopOSDRender", 0, a); dump_arg("NRDisplayStopOSDRender", 1, b);
    long rc = r_g8(a, b, c, d, e, f, g, h);
    logf_("  NRDisplayStopOSDRender -> %ld\n", rc);
    dump_arg("NRDisplayStopOSDRender", 0, a); dump_arg("NRDisplayStopOSDRender", 1, b);
    return rc;
}
static gen4_t r_g9;
static long w_g9(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDpSetCallback(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDpSetCallback", 0, a); dump_arg("NRDpSetCallback", 1, b);
    long rc = r_g9(a, b, c, d, e, f, g, h);
    logf_("  NRDpSetCallback -> %ld\n", rc);
    dump_arg("NRDpSetCallback", 0, a); dump_arg("NRDpSetCallback", 1, b);
    return rc;
}
static gen4_t r_g10;
static long w_g10(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDisplaySetScreenEnableBsp(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDisplaySetScreenEnableBsp", 0, a); dump_arg("NRDisplaySetScreenEnableBsp", 1, b);
    long rc = r_g10(a, b, c, d, e, f, g, h);
    logf_("  NRDisplaySetScreenEnableBsp -> %ld\n", rc);
    dump_arg("NRDisplaySetScreenEnableBsp", 0, a); dump_arg("NRDisplaySetScreenEnableBsp", 1, b);
    return rc;
}
static gen4_t r_g11;
static long w_g11(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDisplaySetDutyValue(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDisplaySetDutyValue", 0, a); dump_arg("NRDisplaySetDutyValue", 1, b);
    long rc = r_g11(a, b, c, d, e, f, g, h);
    logf_("  NRDisplaySetDutyValue -> %ld\n", rc);
    dump_arg("NRDisplaySetDutyValue", 0, a); dump_arg("NRDisplaySetDutyValue", 1, b);
    return rc;
}
static gen4_t r_g12;
static long w_g12(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDisplaySetLuminanceValue(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDisplaySetLuminanceValue", 0, a); dump_arg("NRDisplaySetLuminanceValue", 1, b);
    long rc = r_g12(a, b, c, d, e, f, g, h);
    logf_("  NRDisplaySetLuminanceValue -> %ld\n", rc);
    dump_arg("NRDisplaySetLuminanceValue", 0, a); dump_arg("NRDisplaySetLuminanceValue", 1, b);
    return rc;
}
static gen4_t r_g13;
static long w_g13(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDpSetDataFilterModeBsp(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDpSetDataFilterModeBsp", 0, a); dump_arg("NRDpSetDataFilterModeBsp", 1, b);
    long rc = r_g13(a, b, c, d, e, f, g, h);
    logf_("  NRDpSetDataFilterModeBsp -> %ld\n", rc);
    dump_arg("NRDpSetDataFilterModeBsp", 0, a); dump_arg("NRDpSetDataFilterModeBsp", 1, b);
    return rc;
}
static gen4_t r_g14;
static long w_g14(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDpResetDisplay(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDpResetDisplay", 0, a); dump_arg("NRDpResetDisplay", 1, b);
    long rc = r_g14(a, b, c, d, e, f, g, h);
    logf_("  NRDpResetDisplay -> %ld\n", rc);
    dump_arg("NRDpResetDisplay", 0, a); dump_arg("NRDpResetDisplay", 1, b);
    return rc;
}
static gen4_t r_g15;
static long w_g15(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDisplaySetGammaEnable(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDisplaySetGammaEnable", 0, a); dump_arg("NRDisplaySetGammaEnable", 1, b);
    long rc = r_g15(a, b, c, d, e, f, g, h);
    logf_("  NRDisplaySetGammaEnable -> %ld\n", rc);
    dump_arg("NRDisplaySetGammaEnable", 0, a); dump_arg("NRDisplaySetGammaEnable", 1, b);
    return rc;
}
static gen4_t r_g16;
static long w_g16(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDisplaySetColorTemperature(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDisplaySetColorTemperature", 0, a); dump_arg("NRDisplaySetColorTemperature", 1, b);
    long rc = r_g16(a, b, c, d, e, f, g, h);
    logf_("  NRDisplaySetColorTemperature -> %ld\n", rc);
    dump_arg("NRDisplaySetColorTemperature", 0, a); dump_arg("NRDisplaySetColorTemperature", 1, b);
    return rc;
}
static gen4_t r_g17;
static long w_g17(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDpSetCurrentEdidAndAudioBsp(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDpSetCurrentEdidAndAudioBsp", 0, a); dump_arg("NRDpSetCurrentEdidAndAudioBsp", 1, b);
    long rc = r_g17(a, b, c, d, e, f, g, h);
    logf_("  NRDpSetCurrentEdidAndAudioBsp -> %ld\n", rc);
    dump_arg("NRDpSetCurrentEdidAndAudioBsp", 0, a); dump_arg("NRDpSetCurrentEdidAndAudioBsp", 1, b);
    return rc;
}
static gen4_t r_g18;
static long w_g18(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDpSetHDCPEnable(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDpSetHDCPEnable", 0, a); dump_arg("NRDpSetHDCPEnable", 1, b);
    long rc = r_g18(a, b, c, d, e, f, g, h);
    logf_("  NRDpSetHDCPEnable -> %ld\n", rc);
    dump_arg("NRDpSetHDCPEnable", 0, a); dump_arg("NRDpSetHDCPEnable", 1, b);
    return rc;
}
static gen4_t r_g19;
static long w_g19(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRMmzAlloc(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRMmzAlloc", 0, a); dump_arg("NRMmzAlloc", 1, b);
    long rc = r_g19(a, b, c, d, e, f, g, h);
    logf_("  NRMmzAlloc -> %ld\n", rc);
    dump_arg("NRMmzAlloc", 0, a); dump_arg("NRMmzAlloc", 1, b);
    return rc;
}
static gen4_t r_g20;
static long w_g20(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDpResizeFrame(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDpResizeFrame", 0, a); dump_arg("NRDpResizeFrame", 1, b);
    long rc = r_g20(a, b, c, d, e, f, g, h);
    logf_("  NRDpResizeFrame -> %ld\n", rc);
    dump_arg("NRDpResizeFrame", 0, a); dump_arg("NRDpResizeFrame", 1, b);
    return rc;
}
static gen4_t r_g21;
static long w_g21(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDisplayGetCurrentResolution(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDisplayGetCurrentResolution", 0, a); dump_arg("NRDisplayGetCurrentResolution", 1, b);
    long rc = r_g21(a, b, c, d, e, f, g, h);
    logf_("  NRDisplayGetCurrentResolution -> %ld\n", rc);
    dump_arg("NRDisplayGetCurrentResolution", 0, a); dump_arg("NRDisplayGetCurrentResolution", 1, b);
    return rc;
}
static gen4_t r_g22;
static long w_g22(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDisplayGetPipelineInfo(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDisplayGetPipelineInfo", 0, a); dump_arg("NRDisplayGetPipelineInfo", 1, b);
    long rc = r_g22(a, b, c, d, e, f, g, h);
    logf_("  NRDisplayGetPipelineInfo -> %ld\n", rc);
    dump_arg("NRDisplayGetPipelineInfo", 0, a); dump_arg("NRDisplayGetPipelineInfo", 1, b);
    return rc;
}
static gen4_t r_g23;
static long w_g23(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDpGetConfig(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDpGetConfig", 0, a); dump_arg("NRDpGetConfig", 1, b);
    long rc = r_g23(a, b, c, d, e, f, g, h);
    logf_("  NRDpGetConfig -> %ld\n", rc);
    dump_arg("NRDpGetConfig", 0, a); dump_arg("NRDpGetConfig", 1, b);
    return rc;
}
static gen4_t r_g24;
static long w_g24(long a, long b, long c, long d, long e, long f, long g, long h) {
    logf_("CALL NRDpGetCurrentResolutionBsp(%lx, %lx, %lx, %lx)\n", a, b, c, d);
    dump_arg("NRDpGetCurrentResolutionBsp", 0, a); dump_arg("NRDpGetCurrentResolutionBsp", 1, b);
    long rc = r_g24(a, b, c, d, e, f, g, h);
    logf_("  NRDpGetCurrentResolutionBsp -> %ld\n", rc);
    dump_arg("NRDpGetCurrentResolutionBsp", 0, a); dump_arg("NRDpGetCurrentResolutionBsp", 1, b);
    return rc;
}


/* ---- plugin registry tracing (NRPluginLoad) ---- */
static int devnull_fd = -1;
static int readable(const void *p, size_t n) {
    if (!p || (uintptr_t)p < 0x1000) return 0;
    if (devnull_fd < 0) devnull_fd = open("/dev/null", O_WRONLY);
    return write(devnull_fd, p, n) == (ssize_t)n;
}
static const char *symname(const void *a, char *buf, size_t n) {
    Dl_info di;
    if (a && dladdr(a, &di) && di.dli_fname) {
        const char *lib = strrchr(di.dli_fname, '/'); lib = lib ? lib + 1 : di.dli_fname;
        snprintf(buf, n, "%s+0x%lx%s%s", lib, (unsigned long)((uintptr_t)a - (uintptr_t)di.dli_fbase),
                 di.dli_sname ? " " : "", di.dli_sname ? di.dli_sname : "");
    } else snprintf(buf, n, "?");
    return buf;
}
static void dump_table(const char *tag, const void *t, int n) {
    for (int i = 0; i < n; i++) {
        uint64_t v;
        if (!readable((const uint8_t *)t + i * 8, 8)) break;
        memcpy(&v, (const uint8_t *)t + i * 8, 8);
        char b[256];
        logf_("  %s[%d] = %lx %s\n", tag, i, (unsigned long)v, readable((void *)v, 4) ? symname((void *)v, b, sizeof b) : "");
    }
}
static void guidstr(const void *g, char *o) {
    if (!readable(g, 16)) { strcpy(o, "<bad>"); return; }
    const uint8_t *b = g;
    for (int i = 0; i < 16; i++) sprintf(o + i * 2, "%02x", b[i]);
}
#include <stdlib.h>
#include "proxy.inc"
typedef long (*fn8_t)(long, long, long, long, long, long, long, long);
#define NREG 16
static fn8_t real_getif;
static void *seen_if[256]; static int nseen;
static int ncall;
static long getif_w(long a, long b, long c, long d, long e, long f, long g, long h) {
    void *ra = __builtin_return_address(0);
    long rc = real_getif(a, b, c, d, e, f, g, h);
    if (++ncall <= 600) {
        char gs[40], nb[256]; guidstr((void *)a, gs);
        long sz = (b && readable((void *)b, 8)) ? *(long *)b : -1;
        logf_("GETIF from %s guid %s -> %lx size %ld\n", symname(ra, nb, sizeof nb), gs, rc, sz);
        int k; for (k = 0; k < nseen && seen_if[k] != (void *)rc; k++);
        if (rc && k == nseen && nseen < 256) { seen_if[nseen++] = (void *)rc; int n = sz > 0 && sz <= 0x300 ? (int)(sz / 8) : 8; dump_table(gs, (void *)rc, n); }
    }
    if (rc && access(DIR "proxy.on", F_OK) == 0) {
        Dl_info di; long sz = (b && readable((void *)b, 8)) ? *(long *)b : 0;
        if (dladdr(ra, &di) && di.dli_fname && strstr(di.dli_fname, "perception")) {
            char gs[40]; guidstr((void *)a, gs); gs[8] = 0;
            char tag[16]; snprintf(tag, sizeof tag, "%s%s", strstr(di.dli_fname, "perception") ? "" : "F", gs);
            /* 214cdf45 must keep its label prefix for tramp_pre */
            rc = (long)proxy_host_table((void *)rc, sz, strstr(di.dli_fname, "perception") ? gs : tag);
        }
    }
    return rc;
}
static fn8_t real_load[NREG];
static int nload;
#define LOADW(i) static long load_##i(long a, long b, long c, long d, long e, long f, long g, long h) { \
    char nb[256]; \
    logf_("NRPluginLoad #%d %s reg=%lx\n", i, symname((void *)real_load[i], nb, sizeof nb), a); \
    if (!real_getif && readable((void *)a, 8)) { real_getif = *(fn8_t *)a; *(fn8_t *)a = getif_w; logf_("reg[0] patched\n"); } \
    long rc = real_load[i](a, b, c, d, e, f, g, h); \
    logf_("NRPluginLoad #%d -> %lx\n", i, rc); return rc; }
LOADW(0) LOADW(1) LOADW(2) LOADW(3) LOADW(4) LOADW(5) LOADW(6) LOADW(7)
LOADW(8) LOADW(9) LOADW(10) LOADW(11) LOADW(12) LOADW(13) LOADW(14) LOADW(15)
static const fn8_t load_tab[NREG] = {load_0, load_1, load_2, load_3, load_4, load_5, load_6, load_7,
    load_8, load_9, load_10, load_11, load_12, load_13, load_14, load_15};

__attribute__((constructor)) static void redirect_stdout(void) {
    /* Pilot's run script sends stdout to /dev/null: keep the library's own log */
    int fd = open(DIR "pilot_stdout.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
}

static int getenv_flag(void) { return access(DIR "plughook.on", F_OK) == 0; }
void *dlsym(void *h, const char *name) {
    if (!real_dlsym) real_dlsym = (dlsym_t)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17");
    void *r = real_dlsym(h, name);
    if (!r || !name) return r;
    if (!map_fb && !strncmp(name, "NR", 2)) {
        map_fb = real_dlsym(h, "map_frame_buffer");
        unmap_fb = real_dlsym(h, "unmap_frame_buffer");
    }
    {   /* record every symbol Pilot resolves, once, in order */
        static char seen[16384]; static size_t used;
        size_t L = strlen(name);
        if (L < 120 && used + L + 2 < sizeof(seen)) {
            char key[128]; snprintf(key, sizeof key, "|%s|", name);
            if (!strstr(seen, key)) { memcpy(seen + used, key, L + 2); used += L + 1; seen[used] = 0; logf_("sym %s\n", name); }
        }
    }
    if (!strcmp(name, "NRPluginLoad") && getenv_flag()) {
        for (int i = 0; i < nload; i++) if ((void *)real_load[i] == r) return (void *)load_tab[i];
        if (nload < NREG) { real_load[nload] = (fn8_t)r; return (void *)load_tab[nload++]; }
    }
#define HOOK(sym, realp, wrap) if (!strcmp(name, sym)) { realp = (__typeof__(realp))r; logf_("hooked %s\n", sym); return (void *)wrap; }
    HOOK("NRDisplayConfigService", r_config, w_config);
    HOOK("NRGdcInit", r_gdcinit, w_gdcinit);
    HOOK("NRGdcProcess", r_gdcproc, w_gdcproc);
    HOOK("NRGdcProcessDiscardOnBusy", r_gdcproc_busy, w_gdcproc_busy);
    HOOK("NRDpGetFrame", r_getframe, w_getframe);
    HOOK("NRDpSetDataInterruptEnable", r_irq, w_irq);
    HOOK("NRDisplaySetCurrentResolution", r_g0, w_g0);
    HOOK("NRDisplaySetPipelineInfo", r_g1, w_g1);
    HOOK("NRVsyncStart", r_g2, w_g2);
    HOOK("NRVsyncStop", r_g3, w_g3);
    HOOK("NRVsyncSetCallback", r_g4, w_g4);
    HOOK("NRDisplaySetCallbackEnable", r_g5, w_g5);
    HOOK("NRDisplaySetCallback", r_g6, w_g6);
    HOOK("NRDisplayStartOSDRender", r_g7, w_g7);
    HOOK("NRDisplayStopOSDRender", r_g8, w_g8);
    HOOK("NRDpSetCallback", r_g9, w_g9);
    HOOK("NRDisplaySetScreenEnableBsp", r_g10, w_g10);
    HOOK("NRDisplaySetDutyValue", r_g11, w_g11);
    HOOK("NRDisplaySetLuminanceValue", r_g12, w_g12);
    HOOK("NRDpSetDataFilterModeBsp", r_g13, w_g13);
    HOOK("NRDpResetDisplay", r_g14, w_g14);
    HOOK("NRDisplaySetGammaEnable", r_g15, w_g15);
    HOOK("NRDisplaySetColorTemperature", r_g16, w_g16);
    HOOK("NRDpSetCurrentEdidAndAudioBsp", r_g17, w_g17);
    HOOK("NRDpSetHDCPEnable", r_g18, w_g18);
    HOOK("NRMmzAlloc", r_g19, w_g19);
    if (0) HOOK("NRDpResizeFrame", r_g20, w_g20);
    if (0) HOOK("NRDisplayGetCurrentResolution", r_g21, w_g21);
    HOOK("NRDisplayGetPipelineInfo", r_g22, w_g22);
    HOOK("NRDpGetConfig", r_g23, w_g23);
    if (0) HOOK("NRDpGetCurrentResolutionBsp", r_g24, w_g24);
    return r;
}
