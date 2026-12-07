/*
 * xrealmouse — AirMouse для XREAL One Pro.
 *
 * Гироскоп очков (libimu.so) -> относительные дельты HID-мыши хосту,
 * аппаратные кнопки -> левая/правая кнопка мыши. Пишет отчёты напрямую
 * в /dev/hidg1 (report id 1, 7 байт: кнопки, X int16, Y int16, колесо).
 *
 * Запускается из меню лаунчера (пункт airmouse), останавливается SIGTERM.
 */
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define HID_PATH    "/dev/hidg1"
#define PID_PATH  "/usrdata/opt/var/xrealmouse.pid"
#define CONF_PATH   "/usrdata/opt/var/airmouse.conf"
#define INPUT_PATH  "/dev/input/event0"

#define GYRO_SCALE  (4000.0 / 8388608.0)   /* 20-бит << 4, +-4000 dps */
#define PX_PER_DEG  36.0                   /* базовая скорость, px на градус */
#define DEADZONE    0.25                   /* dps, ниже — дрожание */
#define SMOOTH      0.45                   /* сглаживание угловой скорости */
#define BIAS_LIMIT  2.5                    /* dps */
#define FLUSH_US    8000                   /* 125 Гц */

/* struct input_event на arm64: 24 байта, без linux/input.h (в кросс-сборке его нет) */
struct input_event {
    int64_t sec;
    int64_t usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};
#define EV_KEY 0x01
#ifndef EVIOCGRAB
#define EVIOCGRAB _IOW('E', 0x90, int)   /* эксклюзивный захват устройства ввода */
#endif

#define KEY_GESTURE 373                    /* жест-кнопка: левый клик */
#define KEY_MENU    431                    /* кнопка меню: правый клик */

static double g_speed = PX_PER_DEG;  /* px/град */
static double g_accel = 1.0;         /* 0 = линейно, 1..3 = усиление до (1+accel)x */
static int g_stop_pilot = 0;        /* 1 = морозить Pilot (НЕЛЬЗЯ: он держит USB HID) */
static int g_grab_keys = 1;         /* захватить event0, чтобы Pilot не видел кнопки */
static int g_idle_exit = 0;         /* секунд без движения до автовыхода, 0 = никогда */
static volatile int g_quit = 0;
static uint64_t g_last_activity = 0;
static double g_invert_x = 1.0;
static double g_invert_y = 1.0;
static volatile int g_reload = 0;

static int g_hid = -1;
static int g_verbose = 1;
static int g_buttons = 0;                  /* бит0 = левая, бит1 = правая */
static volatile double g_px = 0.0;         /* недосланные пиксели */
static volatile double g_py = 0.0;

static uint64_t g_last_ts = 0;
static uint64_t g_samples = 0;
static uint64_t g_last_flush = 0;

static double g_rate_y = 0.0, g_rate_p = 0.0;
static double g_bias_y = 0.0, g_bias_p = 0.0;
static double g_prev_y = 0.0, g_prev_p = 0.0;
static int g_still = 0;
static int g_bias_updates = 0;

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}

static double dabs(double x) { return x < 0.0 ? -x : x; }

static double parse_num(const char *s, double dflt) {
    double sign = 1.0, v = 0.0, frac = 0.1;
    int digits = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { sign = -1.0; s++; } else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') { v = v * 10.0 + (double)(*s - '0'); s++; digits++; }
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9') { v += (double)(*s - '0') * frac; frac *= 0.1; s++; digits++; }
    }
    return digits ? sign * v : dflt;
}

/* /usrdata/opt/var/airmouse.conf, по строке key=value:
 *   speed=60    px на градус поворота головы
 *   accel=1     степень ускорения: 0 линейно, 1..3 усиление до 2x..4x
 *   invert_x=0  поменять местами лево/право
 *   invert_y=0  поменять местами верх/низ
 */
static void load_conf(void) {
    int fd = open(CONF_PATH, O_RDONLY);
    if (fd < 0) return;
    char buf[512];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = 0;

    char *p = buf;
    while (*p) {
        char *line = p;
        while (*p && *p != '\n') p++;
        if (*p) *p++ = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = line;
        char *val = eq + 1;
        while (*val == ' ' || *val == '\t') val++;
        if (!strcmp(key, "speed")) {
            double v = parse_num(val, g_speed);
            if (v > 5.0 && v < 2000.0) g_speed = v;
        } else if (!strcmp(key, "accel")) {
            double v = parse_num(val, g_accel);
            if (v < 0.0) v = 0.0;
            if (v > 3.0) v = 3.0;
            g_accel = v;
        } else if (!strcmp(key, "grab_keys")) {
            g_grab_keys = parse_num(val, 1.0) > 0.5 ? 1 : 0;
        } else if (!strcmp(key, "idle_exit")) {
            double v = parse_num(val, 0.0);
            g_idle_exit = v > 0.0 ? (int)v : 0;
        } else if (!strcmp(key, "invert_x")) {
            g_invert_x = parse_num(val, 1.0) > 0.5 ? 1.0 : -1.0;
        } else if (!strcmp(key, "invert_y")) {
            g_invert_y = parse_num(val, 1.0) > 0.5 ? 1.0 : -1.0;
        }
    }
    printf("[xrealmouse] conf: speed=%.1f accel=%.2f invert=%+.0f/%+.0f\n",
           g_speed, g_accel, g_invert_x, g_invert_y);
    printf("[xrealmouse] stop_pilot=%d grab_keys=%d idle_exit=%d\n",
           g_stop_pilot, g_grab_keys, g_idle_exit);
    fflush(stdout);
}
static double dclamp(double x, double lo, double hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

/* Pilot — системный UI очков: он тоже читает кнопки, из-за этого клики дерутся.
 * На время режима держим его на SIGSTOP, повторяя попытку раз в секунду. */
static void pilot_signal(int sig) {
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        char comm[32];
        ssize_t n = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        if (n <= 0) continue;
        comm[n] = 0;
        if (strncmp(comm, "pilot", 5) == 0) {
            kill((pid_t)strtol(e->d_name, NULL, 10), sig);
        }
    }
    closedir(d);
}

static void hid_open(void) {
    if (g_hid >= 0) return;
    g_hid = open(HID_PATH, O_WRONLY | O_NONBLOCK);
    if (g_hid < 0 && g_verbose) {
        printf("[xrealmouse] cannot open %s\n", HID_PATH);
        fflush(stdout);
    }
}

static void send_report(int buttons, int dx, int dy, int wheel) {
    unsigned char r[7];
    if (g_hid < 0) hid_open();
    if (g_hid < 0) return;
    r[0] = 0x01;
    r[1] = (unsigned char)buttons;
    r[2] = (unsigned char)(dx & 0xff);
    r[3] = (unsigned char)((dx >> 8) & 0xff);
    r[4] = (unsigned char)(dy & 0xff);
    r[5] = (unsigned char)((dy >> 8) & 0xff);
    r[6] = (unsigned char)wheel;
    if (write(g_hid, r, sizeof(r)) < 0) {
        close(g_hid);
        g_hid = -1;
    }
}

/* Отдаёт накопленное движение одним отчётом (или отчёт о состоянии кнопок). */
static void flush_motion(int force) {
    int dx = (int)g_px;
    int dy = (int)g_py;
    if (!force && dx == 0 && dy == 0) return;
    if (dx > 3000) dx = 3000;
    if (dx < -3000) dx = -3000;
    if (dy > 3000) dy = 3000;
    if (dy < -3000) dy = -3000;
    g_px -= (double)dx;
    g_py -= (double)dy;
    send_report(g_buttons, dx, dy, 0);
    g_last_flush = now_us();
}

static void parse_packet(const unsigned char *p) {
    if (p[0] != 2) return;

    uint64_t ts = 0;
    uint32_t flags = 0;
    int32_t rgx = 0, rgy = 0, rgz = 0;
    memcpy(&ts, p + 0x05, 8);
    memcpy(&flags, p + 0x15, 4);
    memcpy(&rgx, p + 0x19, 4);
    memcpy(&rgy, p + 0x1d, 4);
    memcpy(&rgz, p + 0x21, 4);

    if ((flags & 0x0b) != 0x0b) return;
    if (ts == g_last_ts) return;

    /* info_anglvel_matrix = [0,-1,0; 1,0,0; 0,0,1] */
    double rx = -(double)rgy * GYRO_SCALE;
    double ry =  (double)rgx * GYRO_SCALE;
    double rz =  (double)rgz * GYRO_SCALE;

    g_samples++;
    if (g_samples == 1 && g_verbose) {
        printf("[xrealmouse] first sample: gyro %.2f %.2f %.2f dps\n", rx, ry, rz);
        fflush(stdout);
    }

    double dt = 0.0;
    if (g_last_ts > 0 && ts > g_last_ts) {
        dt = (double)(ts - g_last_ts) * 1e-9;
        if (dt > 0.05) dt = 0.0;   /* пропуск пакетов: не рывком */
    }
    g_last_ts = ts;

    double dy = dabs(ry - g_prev_y);
    double dp = dabs(rz - g_prev_p);
    g_prev_y = ry;
    g_prev_p = rz;

    if (dabs(ry) < 2.0 && dabs(rz) < 2.0 && dy < 0.4 && dp < 0.4) {
        if (++g_still >= 40) {
            double k = g_bias_updates < 100 ? 0.02 : 0.001;
            g_bias_y = dclamp(g_bias_y + (ry - g_bias_y) * k, -BIAS_LIMIT, BIAS_LIMIT);
            g_bias_p = dclamp(g_bias_p + (rz - g_bias_p) * k, -BIAS_LIMIT, BIAS_LIMIT);
            g_bias_updates++;
        }
    } else {
        g_still = 0;
    }

    double cy = ry - g_bias_y;   /* pitch: + = вниз */
    double cz = rz - g_bias_p;   /* yaw:   + = влево */

    if (dabs(cy) < DEADZONE) cy = 0.0;
    if (dabs(cz) < DEADZONE) cz = 0.0;

    g_rate_y += (cy - g_rate_y) * SMOOTH;
    g_rate_p += (cz - g_rate_p) * SMOOTH;

    if (dt > 0.0) {
        /* ускорение: чем быстрее поворот, тем выше gain (до 1+accel раз) */
        double gx = g_speed, gy = g_speed;
        if (g_accel > 0.0) {
            double ax = dabs(g_rate_p) / 15.0;
            double ay = dabs(g_rate_y) / 15.0;
            if (ax > 1.0) ax = 1.0;
            if (ay > 1.0) ay = 1.0;
            gx = g_speed * (1.0 + g_accel * ax);
            gy = g_speed * (1.0 + g_accel * ay);
        }
        if (dabs(g_rate_p) > 1.0 || dabs(g_rate_y) > 1.0) g_last_activity = now_us();
        g_py += g_rate_y * dt * gy * g_invert_y;        /* голова вниз -> курсор вниз */
        g_px += -g_rate_p * dt * gx * g_invert_x;       /* голова вправо -> курсор вправо */
    }
}

static void on_batch(const void *data, int len) {
    const unsigned char *buf = (const unsigned char *)data;
    if (!buf || len < 128) return;
    if (len >= 0x34 + 128) {
        int count = (len - 0x34) / 128;
        if (count > 10) count = 10;
        for (int i = 0; i < count; i++) parse_packet(buf + 0x34 + i * 128);
    } else {
        parse_packet(buf);
    }
}

static void on_hup(int sig) {
    (void)sig;
    g_reload = 1;
}

/* /dev/shm/xreal_pose from phost (Pilot-free DP host): read pose without touching libimu */
struct xreal_pose_shm {
    volatile uint32_t seq;
    volatile uint32_t valid;
    volatile uint64_t t_ns;
    volatile uint64_t mono_ns;
    volatile float q[4];
    volatile float pos[3];
    volatile uint64_t packets;
};

static void pose_shm_step(const struct xreal_pose_shm *sh, double prev_q[4], int *have_prev, uint64_t *prev_t) {
    double q[4];
    uint32_t s1, s2;
    uint64_t t_ns;
    int valid;
    int tries = 0;
    do {
        s1 = sh->seq;
        __sync_synchronize();
        valid = (int)sh->valid;
        t_ns = sh->t_ns;
        for (int i = 0; i < 4; i++) q[i] = sh->q[i];
        __sync_synchronize();
        s2 = sh->seq;
    } while ((s1 != s2 || (s1 & 1)) && ++tries < 16);
    if (!valid || tries >= 16) return;
    if (!*have_prev) {
        memcpy(prev_q, q, sizeof(q));
        *prev_t = t_ns;
        *have_prev = 1;
        return;
    }
    double dt = (*prev_t > 0 && t_ns > *prev_t) ? (double)(t_ns - *prev_t) * 1e-9 : 0.008;
    if (dt <= 0.0005 || dt > 0.1) {
        memcpy(prev_q, q, sizeof(q));
        *prev_t = t_ns;
        return;
    }
    /* dq = q_prev^-1 * q; head frame: X right (pitch), Y forward, Z up (yaw) */
    double px = prev_q[0], py = prev_q[1], pz = prev_q[2], pw = prev_q[3];
    double dqx =  pw * q[0] - px * q[3] - py * q[2] + pz * q[1];
    double dqz =  pw * q[2] - px * q[1] + py * q[0] - pz * q[3];
    double dqw =  pw * q[3] + px * q[0] + py * q[1] + pz * q[2];
    if (dqw < 0.0) { dqx = -dqx; dqz = -dqz; }
    memcpy(prev_q, q, sizeof(q));
    *prev_t = t_ns;

    const double rad2deg = 57.29577951308232;
    double cy = (-2.0 * dqx * rad2deg) / dt;   /* pitch: + = down */
    double cz = ( 2.0 * dqz * rad2deg) / dt;   /* yaw:   + = left */
    if (dabs(cy) < DEADZONE) cy = 0.0;
    if (dabs(cz) < DEADZONE) cz = 0.0;

    g_rate_y += (cy - g_rate_y) * SMOOTH;
    g_rate_p += (cz - g_rate_p) * SMOOTH;

    double gx = g_speed, gy = g_speed;
    if (g_accel > 0.0) {
        double ax = dabs(g_rate_p) / 15.0;
        double ay = dabs(g_rate_y) / 15.0;
        if (ax > 1.0) ax = 1.0;
        if (ay > 1.0) ay = 1.0;
        gx = g_speed * (1.0 + g_accel * ax);
        gy = g_speed * (1.0 + g_accel * ay);
    }
    if (dabs(g_rate_p) > 1.0 || dabs(g_rate_y) > 1.0) g_last_activity = now_us();
    g_py += g_rate_y * dt * gy * g_invert_y;
    g_px += -g_rate_p * dt * gx * g_invert_x;
}

static void on_term(int sig) {
    (void)sig;
    g_quit = 1;
}


/* Гироскоп и магнитометр в простое выключены (энергосбережение): 800 Гц прерываний
 * стоят ~12 % ядра. AirMouse включает буферы IIO на время режима и гасит обратно. */
static void iio_wr(const char *dir, const char *name, const char *val) {
    char path[220];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(val, f);
    fclose(f);
}

static int g_iio_on = 0;

static void iio_sensors(int on) {
    DIR *d = opendir("/sys/bus/iio/devices");
    if (!d) return;
    char imu[80] = "", mag[80] = "";
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!imu[0] && !strncmp(e->d_name, "icm45600_", 9)) snprintf(imu, sizeof imu, "%s", e->d_name);
        else if (!mag[0] && !strncmp(e->d_name, "mmc5603", 7)) snprintf(mag, sizeof mag, "%s", e->d_name);
    }
    closedir(d);
    if (!imu[0]) return;
    char dir[120], mdir[120];
    snprintf(dir, sizeof dir, "/sys/bus/iio/devices/%s", imu);
    if (mag[0]) snprintf(mdir, sizeof mdir, "/sys/bus/iio/devices/%s", mag);
    if (on) {
        iio_wr(dir, "in_accel_enable", "0");
        iio_wr(dir, "in_anglvel_enable", "0");
        iio_wr(dir, "scan_elements/in_accel_en", "1");
        iio_wr(dir, "buffer/length", "2048");
        iio_wr(dir, "buffer/enable", "1");
        iio_wr(dir, "misc_batchmode_timeout", "0");
        iio_wr(dir, "in_high_res_mode", "1");
        iio_wr(dir, "in_accel_scale", "4");
        iio_wr(dir, "in_accel_rate", "800");
        iio_wr(dir, "in_accel_enable", "1");
        iio_wr(dir, "in_anglvel_scale", "4");
        iio_wr(dir, "in_anglvel_rate", "800");
        iio_wr(dir, "in_anglvel_enable", "1");
        if (mag[0]) iio_wr(mdir, "buffer/enable", "1");
        g_iio_on = 1;
    } else if (g_iio_on) {
        iio_wr(dir, "in_accel_enable", "0");
        iio_wr(dir, "in_anglvel_enable", "0");
        iio_wr(dir, "buffer/enable", "0");
        if (mag[0]) iio_wr(mdir, "buffer/enable", "0");
        g_iio_on = 0;
    }
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    load_conf();
    signal(SIGHUP, on_hup);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);

    {
        int pf = open(PID_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (pf >= 0) {
            char pidbuf[16];
            int len = snprintf(pidbuf, sizeof(pidbuf), "%d\n", (int)getpid());
            if (write(pf, pidbuf, (size_t)len) < 0) { /* не критично */ }
            close(pf);
        }
    }
    if (g_stop_pilot) {
        pilot_signal(SIGSTOP);
        printf("[xrealmouse] pilot paused\n");
        fflush(stdout);
    }

    if (g_verbose) {
        printf("[xrealmouse] start\n");
        fflush(stdout);
    }

    hid_open();

    int kfd = open(INPUT_PATH, O_RDONLY | O_NONBLOCK);
    if (kfd < 0) {
        printf("[xrealmouse] cannot open %s\n", INPUT_PATH);
        fflush(stdout);
    } else if (g_grab_keys) {
        int rc = ioctl(kfd, EVIOCGRAB, 1);
        printf("[xrealmouse] EVIOCGRAB -> %d\n", rc);
        fflush(stdout);
        if (rc != 0) {
            /* устройство занято (открыто меню лаунчера): без захвата кнопки достанутся
             * и Pilot, поэтому режим не включаем */
            printf("[xrealmouse] event0 busy, refusing to start\n");
            fflush(stdout);
            unlink(PID_PATH);
            return 1;
        }
    }

    /* Prefer /dev/shm/xreal_pose when phost is running (Pilot-free DP host) so we never
     * call NRImuStart/NRImuStop and disturb phost's 3DoF filter. */
    struct xreal_pose_shm *pose_shm = NULL;
    double pose_prev_q[4] = {0, 0, 0, 1};
    int pose_have_prev = 0;
    uint64_t pose_prev_t = 0;
    {
        int pfd_shm = open("/dev/shm/xreal_pose", O_RDONLY);
        if (pfd_shm >= 0) {
            void *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, pfd_shm, 0);
            close(pfd_shm);
            if (m != MAP_FAILED) {
                struct xreal_pose_shm *sh = (struct xreal_pose_shm *)m;
                uint64_t p0 = sh->packets;
                usleep(40000);
                if (sh->valid && sh->packets != p0) {
                    pose_shm = sh;
                    printf("[xrealmouse] using /dev/shm/xreal_pose (phost active)\n");
                    fflush(stdout);
                } else {
                    munmap(m, 4096);
                }
            }
        }
    }

    int (*imu_stop)(void) = NULL;
    if (!pose_shm) {
        void *lib = dlopen("/lib/libimu.so", RTLD_LAZY);
        if (!lib) {
            printf("[xrealmouse] dlopen libimu failed: %s\n", dlerror());
            fflush(stdout);
            return 2;
        }
        int (*set_cb_eis)(void (*)(const void *, int)) = dlsym(lib, "NRImuSetCallback_EIS");
        int (*set_cb)(void (*)(const void *, int)) = dlsym(lib, "NRImuSetCallback");
        int (*imu_start)(void) = dlsym(lib, "NRImuStart");
        imu_stop = dlsym(lib, "NRImuStop");
        if ((!set_cb_eis && !set_cb) || !imu_start || !imu_stop) {
            printf("[xrealmouse] libimu symbols missing\n");
            fflush(stdout);
            return 3;
        }
        iio_sensors(1);
        if (imu_start() != 0) {
            printf("[xrealmouse] NRImuStart failed\n");
            fflush(stdout);
            return 4;
        }
        if (set_cb_eis) set_cb_eis(on_batch);
        if (set_cb) set_cb(on_batch);
    }

    if (g_verbose) {
        printf("[xrealmouse] IMU running (%s), hidg %d, input fd %d\n",
               pose_shm ? "xreal_pose" : "libimu", g_hid, kfd);
        fflush(stdout);
    }

    struct pollfd pfd;
    pfd.fd = kfd;
    pfd.events = POLLIN;

    int tick = 0;
    for (;;) {
        if (g_quit) break;

        int pr = kfd >= 0 ? poll(&pfd, 1, FLUSH_US / 1000) : (usleep(FLUSH_US), 0);

        if (g_reload) {
            g_reload = 0;
            load_conf();
        }

        /* раз в секунду: Pilot мог проснуться (лаунчер делает SIGCONT) */
        if (g_stop_pilot && ++tick >= 125) {
            tick = 0;
            pilot_signal(SIGSTOP);
        }

        if (pr > 0 && (pfd.revents & POLLIN)) {
            struct input_event ev;
            for (;;) {
                ssize_t n = read(kfd, &ev, sizeof(ev));
                if (n != (ssize_t)sizeof(ev)) break;
                if (ev.type != EV_KEY) continue;
                if (ev.value == 2) continue;   /* автоповтор */
                int bit = 0;
                if (ev.code == KEY_GESTURE) bit = 1;
                else if (ev.code == KEY_MENU) bit = 2;
                else continue;
                if (ev.value == 1) g_buttons |= bit;
                else g_buttons &= ~bit;
                g_last_activity = now_us();
                flush_motion(1);
                if (g_verbose) {
                    printf("[xrealmouse] key %d -> buttons %d\n", ev.code, g_buttons);
                    fflush(stdout);
                }
            }
        }

        if (pose_shm) pose_shm_step(pose_shm, pose_prev_q, &pose_have_prev, &pose_prev_t);
        flush_motion(0);

        /* выход: центр + ALT вместе, дважды (каждое нажатие пары — один клик).
         * Отсчёт по фронту «оба нажаты», поэтому подходит и одновременное нажатие,
         * и последовательное (центр, затем ALT, не отпуская). */
        {
            static int both_armed = 0;
            static int combo_hits = 0;
            static uint64_t combo_last = 0;
            if (g_buttons == 3) {
                if (!both_armed) {
                    both_armed = 1;
                    if (now_us() - combo_last > 2000000ull) combo_hits = 0;
                    combo_hits++;
                    combo_last = now_us();
                    printf("[xrealmouse] combo %d/2\n", combo_hits);
                    fflush(stdout);
                    if (combo_hits >= 2) {
                        printf("[xrealmouse] exit combo: done\n");
                        fflush(stdout);
                        break;
                    }
                }
            } else {
                both_armed = 0;
            }
        }

        /* автовыход по простою */
        if (g_idle_exit > 0) {
            if (!g_last_activity) g_last_activity = now_us();
            if (now_us() - g_last_activity > (uint64_t)g_idle_exit * 1000000ull) {
                printf("[xrealmouse] idle %ds: exit\n", g_idle_exit);
                fflush(stdout);
                break;
            }
        }
    }

    /* последний отчёт с нулевыми кнопками: иначе хост остаётся с «зажатой»
     * кнопкой (курсор тащится, клики не срабатывают) */
    for (int i = 0; i < 3; i++) send_report(0, 0, 0, 0);

    if (kfd >= 0 && g_grab_keys) ioctl(kfd, EVIOCGRAB, 0);
    if (g_stop_pilot) {
        pilot_signal(SIGCONT);
        printf("[xrealmouse] pilot resumed\n");
    }
    if (pose_shm) {
        munmap(pose_shm, 4096);
    } else {
        if (imu_stop) imu_stop();
        iio_sensors(0);
    }
    unlink(PID_PATH);
    printf("[xrealmouse] stop\n");
    fflush(stdout);
    return 0;
}
