/* xreal_fpsguard - publish dprx_video_attrs/fps without ever touching the RX registers
 * while the DP video clock is stopped.
 *
 * Reading that attribute with cgu_dp_vid_clk off hangs the SoC; nmi_watchdog=panic plus
 * dw_wdt then turn it into a reset loop (measured on One Pro, 2026-12: cpufreqd polled fps
 * every few seconds and S47-dp read it right after an EDID switch - both boots died ~0.3 s
 * after "link up").
 *
 * The hazard belongs to the register, not to a particular reader, so the fix is one choke
 * point: this daemon keeps a RAM file bind-mounted over the attribute and publishes the real
 * value only while the clock runs (and no hold is requested), 0 otherwise. Every reader on
 * the device - launcher, player, plex, cpufreqd, shell scripts, anything written later -
 * then reads a plain file and cannot hang the machine.
 *
 * /tmp/dp-fps.hold exists  -> publish 0 (the launcher asks for "link down" that way while
 * it drops HPD; dp-edid.sh holds it across an EDID switch).
 *
 * The real value is read through a descriptor opened before the bind mount: sysfs attrs are
 * re-readable at offset 0 via pread, so the mount can stay forever.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define FPS_PATH "/sys/devices/platform/soc/a0a0000.dp/dprx_video_attrs/fps"
#define CLK_PATH "/sys/kernel/debug/clk/cgu_dp_vid_clk/clk_enable_count"
#define MASK_PATH "/tmp/xr-dp-fps"
#define REAL_PATH "/tmp/xr-dp-fps.real"   /* bind of the real attribute, read fresh each tick */
#define HOLD_PATH "/tmp/dp-fps.hold"
#define LOG_PATH "/usrdata/opt/var/log/fpsguard.log"
#define TICK_MS 300
#define REMOUNT_EVERY_MS 5000

static void logline(const char *fmt, ...) {
    char msg[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg - 4, fmt, ap);
    va_end(ap);
    int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    char up[32] = "";
    int uf = open("/proc/uptime", O_RDONLY);
    if (uf >= 0) {
        ssize_t n = read(uf, up, sizeof up - 1);
        if (n > 0) { up[n] = 0; char *sp = strchr(up, ' '); if (sp) *sp = 0; } else up[0] = 0;
        close(uf);
    }
    char line[512];
    int len = snprintf(line, sizeof line, "%s %s\n", up, msg);
    if (len > 0) { ssize_t w = write(fd, line, (size_t)len); (void)w; }
    close(fd);
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Parse the leading digits of an attribute by hand: glibc >= 2.38 redirects strtol to
 * __isoc23_strtol, which an older target libc does not export, and the value here is always
 * a plain decimal. */
static int parse_int(const char *s) {
    int v = 0, seen = 0;
    while (*s == ' ' || *s == '\t') s++;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; seen = 1; }
    return seen ? v : -1;
}

/* Read an attribute by path. A kept descriptor does not work: these attributes are
 * seq_file based, so a second read on the same open file returns EOF - the first version of
 * this daemon published 0 forever because of exactly that. */
static int read_int_path(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    char buf[32];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    return parse_int(buf);
}

static int is_mounted(void) {
    FILE *f = fopen("/proc/mounts", "r");
    if (!f) return 0;
    char line[512];
    int hit = 0;
    while (fgets(line, sizeof line, f))
        if (strstr(line, " " FPS_PATH " ")) { hit = 1; break; }
    fclose(f);
    return hit;
}

static int publish(int value) {
    int fd = open(MASK_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    char v[16];
    int len = snprintf(v, sizeof v, "%d\n", value);
    ssize_t w = write(fd, v, (size_t)len);
    close(fd);
    return w == (ssize_t)len ? 0 : -1;
}

static int is_mounted_at(const char *path) {
    FILE *f = fopen("/proc/mounts", "r");
    if (!f) return 0;
    char line[512];
    int hit = 0;
    while (fgets(line, sizeof line, f))
        if (strstr(line, " ")) {
            char *p = strstr(line, path);
            if (p && (p[strlen(path)] == ' ')) { hit = 1; break; }
        }
    fclose(f);
    return hit;
}

/* Bind the real attribute somewhere readable first: once MASK_PATH sits on top of it, the
 * only way to the register is a separate mount of the same file. */
static int ensure_real(void) {
    if (is_mounted_at(REAL_PATH)) return 0;
    int fd = open(REAL_PATH, O_WRONLY | O_CREAT, 0644);
    if (fd < 0) { logline("real: cannot create %s (%s)", REAL_PATH, strerror(errno)); return -1; }
    close(fd);
    if (mount(FPS_PATH, REAL_PATH, NULL, MS_BIND, NULL) != 0) {
        logline("real: bind %s -> %s failed (%s)", FPS_PATH, REAL_PATH, strerror(errno));
        return -1;
    }
    logline("real: %s bound to %s", FPS_PATH, REAL_PATH);
    return 0;
}

static int ensure_mask(void) {
    if (is_mounted()) return 0;
    int fd = open(MASK_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { logline("mask: cannot create %s (%s)", MASK_PATH, strerror(errno)); return -1; }
    if (write(fd, "0\n", 2) != 2) { /* best effort */ }
    close(fd);
    if (mount(MASK_PATH, FPS_PATH, NULL, MS_BIND, NULL) != 0) {
        logline("mask: bind failed (%s)", strerror(errno));
        return -1;
    }
    logline("mask: %s bound over the fps attribute", MASK_PATH);
    return 0;
}

int main(void) {
    if (read_int_path(CLK_PATH) < 0) {
        logline("fatal: cannot read %s - no mask, readers stay exposed", CLK_PATH);
        return 1;
    }
    ensure_real();
    ensure_mask();
    logline("start: publishing fps, hold file %s, tick %d ms", HOLD_PATH, TICK_MS);

    int published = -1, last_hold = -1;
    long long next_mount = now_ms() + REMOUNT_EVERY_MS;
    for (;;) {
        int clk = read_int_path(CLK_PATH);
        int hold = access(HOLD_PATH, F_OK) == 0;
        int value = 0;
        if (clk > 0 && !hold) {
            int fps = read_int_path(REAL_PATH);
            if (fps > 0) value = fps;
        }
        if (value != published) {
            if (publish(value) == 0) {
                if (published < 0) logline("publishing %d", value);
                else logline("publishing %d (was %d)%s", value, published, hold ? " [hold]" : "");
                published = value;
            }
        }
        if (hold != last_hold) {
            logline("hold %s", hold ? "on" : "off");
            last_hold = hold;
        }
        if (now_ms() >= next_mount) {
            next_mount = now_ms() + REMOUNT_EVERY_MS;
            ensure_real();   /* the whole chain has to be re-established if it was torn down */
            ensure_mask();   /* someone (a stale launcher, an old dp-edid.sh) may umount it */
        }
        usleep(TICK_MS * 1000);
    }
    return 0;
}
