/* On-screen keyboard for the temple buttons: Russian + English, no extra
 * hardware needed (the firmware has no Bluetooth and the USB port is a device
 * port, so a physical keyboard cannot be attached). */

#include "keyboard.h"

#include "hw.h"
#include "keys.h"

#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

struct kb_pose_shm {
    volatile uint32_t seq;
    volatile uint32_t valid;
    volatile uint64_t t_ns;
    volatile uint64_t mono_ns;
    volatile float    q[4];
    volatile float    pos[3];
    volatile uint64_t packets;
};

static int kb_read_yp(struct kb_pose_shm *sh, double *yaw, double *pitch) {
    if (!sh) return 0;
    double q[4];
    uint32_t s1, s2;
    int tries = 0;
    do {
        s1 = sh->seq; __sync_synchronize();
        for (int i = 0; i < 4; i++) q[i] = sh->q[i];
        __sync_synchronize(); s2 = sh->seq;
    } while ((s1 != s2 || (s1 & 1)) && ++tries < 6);
    if (tries >= 6 || !sh->valid) return 0;
    double x = q[0], y = q[1], z = q[2], w = q[3];
    *yaw   = atan2(2.0 * (w * y + x * z), 1.0 - 2.0 * (x * x + y * y));
    double sp = 2.0 * (w * x - y * z);
    if (sp > 1.0) sp = 1.0;
    if (sp < -1.0) sp = -1.0;
    *pitch = asin(sp);
    return 1;
}

static double kb_wrap_pi(double a) {
    while (a > 3.141592653589793)  a -= 6.283185307179586;
    while (a < -3.141592653589793) a += 6.283185307179586;
    return a;
}

#define ROWS 5
#define MAXCOLS 13
#define TEXT_MAX 96

static const char *const layout_en[ROWS][MAXCOLS] = {
    {"q", "w", "e", "r", "t", "y", "u", "i", "o", "p", NULL},
    {"a", "s", "d", "f", "g", "h", "j", "k", "l", NULL},
    {"z", "x", "c", "v", "b", "n", "m", ".", ",", "?", NULL},
    {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0", ":", "/", "-"},
    {"SP", "DEL", "OK", "RU", "ESC", NULL},
};

static const char *const layout_ru[ROWS][MAXCOLS] = {
    {"й", "ц", "у", "к", "е", "н", "г", "ш", "щ", "з", "х", "ъ", NULL},
    {"ф", "ы", "в", "а", "п", "р", "о", "л", "д", "ж", "э", NULL},
    {"я", "ч", "с", "м", "и", "т", "ь", "б", "ю", "ё", NULL},
    {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0", ":", "/", "-"},
    {"SP", "DEL", "OK", "EN", "ESC", NULL},
};

/* время в миллисекундах (монотонное) */
static int64_t now_ms_kb(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int row_len(const char *const row[MAXCOLS]) {
    int n = 0;
    while (n < MAXCOLS && row[n]) n++;
    return n;
}

/* Удаляет последний символ UTF-8 из строки. */
static void drop_last(char *text) {
    size_t len = strlen(text);
    if (len == 0) return;
    size_t i = len - 1;
    while (i > 0 && ((unsigned char)text[i] & 0xc0) == 0x80) i--;
    text[i] = '\0';
}

static void append(char *text, const char *glyph) {
    size_t len = strlen(text);
    size_t add = strlen(glyph);
    if (len + add + 1 >= TEXT_MAX) return;
    memcpy(text + len, glyph, add);
    text[len + add] = '\0';
}

#define KB_HEIGHT_PCT 25   /* доля высоты экрана под клавиатуру */

static void draw_keyboard(struct osd *d, int lang, int row, int col, const char *title, const char *text,
                          double aim_x, double aim_y) {
    const char *const(*layout)[MAXCOLS] = lang ? layout_ru : layout_en;
    int w = d->width, h = d->height;
    int kb_h = h * KB_HEIGHT_PCT / 100;
    int field_h = h / 18;
    int top = h - kb_h - field_h;
    int margin = w / 40;

    /* Строка ввода — сразу над клавиатурой, остальной экран не закрываем. */
    osd_box(d, 0, top, w, field_h, 30, 34, 48);
    osd_text(d, margin, top + (field_h - 24) / 2, title, 3, 20);
    int label_w = (int)strlen(title) * 27 + margin * 2;
    osd_text(d, label_w, top + (field_h - 32) / 2, text, 4, 0);
    int caret = label_w + (int)strlen(text) * 36 + 4;
    osd_fill(d, caret, top + 10, 6, field_h - 20, 220);

    /* Клавиши */
    osd_box(d, 0, top + field_h, w, kb_h, 16, 18, 26);
    int cell_w = (w - 2 * margin) / MAXCOLS;
    int cell_h = kb_h / ROWS;
    int base_y = top + field_h;

    for (int r = 0; r < ROWS; r++) {
        int len = row_len(layout[r]);
        int row_w = cell_w * len;
        int x0 = (w - row_w) / 2;
        for (int c = 0; c < len; c++) {
            int x = x0 + c * cell_w;
            int y = base_y + r * cell_h;
            int sel = (r == row && c == col);
            osd_box(d, x + 2, y + 2, cell_w - 4, cell_h - 4,
                    sel ? 120 : 34, sel ? 170 : 40, sel ? 240 : 56);
            const char *g = layout[r][c];
            int scale = strlen(g) > 1 ? 2 : 3;
            int gw = (int)strlen(g) * (8 * scale + scale);
            int gy = y + (cell_h - 8 * scale) / 2;
            osd_text(d, x + (cell_w - gw) / 2, gy, g, scale, 0);
        }
    }
    /* High-visibility gaze crosshair centered on the active key (zero sub-key redraw lag) */
    if (aim_x >= 0.0 && aim_y >= 0.0) {
        int len = row_len(layout[row]);
        int row_w = cell_w * len;
        int x0 = (w - row_w) / 2;
        int px = x0 + col * cell_w + cell_w / 2;
        int py = base_y + row * cell_h + cell_h / 2;
        osd_box(d, px - 14, py - 2, 28, 4, 80, 240, 255);
        osd_box(d, px - 2, py - 14, 4, 28, 80, 240, 255);
        osd_box(d, px - 4, py - 4, 8, 8, 255, 255, 255);
    }
}

void draw_keyboard_preview(struct osd *d, const char *title, const char *text) {
    osd_box(d, 0, 0, d->width, d->height, 8, 8, 12);
    osd_text(d, d->width / 40, d->height / 24, "keyboard preview: 25% of the screen", 2, 40);
    draw_keyboard(d, 0, 3, 0, title, text, -1.0, -1.0);
}

int keyboard_run(struct osd *d, int kfd, const char *title, const char *initial,
                 char *out, __SIZE_TYPE__ out_sz) {
    if (!out || out_sz == 0) return 0;
    char text[TEXT_MAX];
    text[0] = '\0';
    if (initial) {
        size_t len = strlen(initial);
        if (len >= TEXT_MAX) len = TEXT_MAX - 1;
        memcpy(text, initial, len);
        text[len] = '\0';
    }

    int lang = 0;   /* 0 = EN, 1 = RU */
    int row = 2, col = 4;
    int64_t start = now_ms_kb();

    /* Lock dpgdc in strict Anchor mode while keyboard is open (no Follow / no auto-recenter) */
    {
        int lfd = open("/tmp/anchor_lock", O_WRONLY | O_CREAT, 0644);
        if (lfd >= 0) close(lfd);
    }

    /* Attach /dev/shm/xreal_pose for built-in AirMouse (head-aim) key selection */
    struct kb_pose_shm *psh = NULL;
    int pfd = open("/dev/shm/xreal_pose", O_RDONLY);
    if (pfd >= 0) {
        void *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, pfd, 0);
        close(pfd);
        if (m != MAP_FAILED) psh = (struct kb_pose_shm *)m;
    }
    double yaw0 = 0.0, pitch0 = 0.0, last_y = 0.0, last_p = 0.0;
    int have_pose = kb_read_yp(psh, &yaw0, &pitch0);
    last_y = yaw0; last_p = pitch0;
    int btn_lock = 0; /* pause head-aim briefly after +/- button step until head moves */
    double cur_nx = have_pose ? 0.5 : -1.0, cur_ny = have_pose ? 0.5 : -1.0;
    double sm_dy = 0.0, sm_dp = 0.0;
    int kb_band_top = d->height - (d->height * KB_HEIGHT_PCT / 100) - (d->height / 18) - 4;
    if (kb_band_top < 0) kb_band_top = 0;

    draw_keyboard(d, lang, row, col, title, text, cur_nx, cur_ny);
    osd_present(d);
    osd_sync_comp_bg(d); /* populate unchanged top area in all 3 ring buffers once */

    for (;;) {
        struct pollfd p = {.fd = kfd, .events = POLLIN};
        int ready = poll(&p, 1, 16); /* 60 Hz snappy head-aim */
        int dirty = 0;
        int done = -1;

        /* Temple tap inside keyboard: any multi-tap (2x/3x/4x) on Right temple closes cleanly */
        {
            int tcnt = 0;
            char tside = 0;
            if (hw_poll_temple_tap(&tcnt, &tside)) {
                if (tside == 'R' && tcnt >= 2) done = 0;
            }
        }

        /* AirMouse head-aim: responsive 60 Hz tracking, partial-band present (~6 ms) */
        if (have_pose) {
            double cy = 0.0, cp = 0.0;
            if (kb_read_yp(psh, &cy, &cp)) {
                double mv = fabs(kb_wrap_pi(cy - last_y)) + fabs(cp - last_p);
                if (btn_lock && mv > 0.025) btn_lock = 0;
                if (!btn_lock) {
                    const char *const(*layout)[MAXCOLS] = lang ? layout_ru : layout_en;
                    double dy = -kb_wrap_pi(cy - yaw0);
                    double dp = (cp - pitch0);
                    sm_dy += (dy - sm_dy) * 0.75;
                    sm_dp += (dp - sm_dp) * 0.75;
                    double nx = (sm_dy / 0.18) * 0.5 + 0.5;
                    double ny = (sm_dp / 0.085) * 0.5 + 0.5;
                    if (nx < 0.0) nx = 0.0; else if (nx > 0.999) nx = 0.999;
                    if (ny < 0.0) ny = 0.0; else if (ny > 0.999) ny = 0.999;
                    int nr = (int)(ny * ROWS);
                    if (nr < 0) nr = 0; else if (nr >= ROWS) nr = ROWS - 1;
                    int rlen = row_len(layout[nr]);
                    int nc = (int)(nx * rlen);
                    if (nc < 0) nc = 0; else if (nc >= rlen) nc = rlen - 1;
                    if (nr != row || nc != col) {
                        row = nr;
                        col = nc;
                        cur_nx = nx;
                        cur_ny = ny;
                        dirty = 1;
                        start = now_ms_kb();
                    }
                    last_y = cy; last_p = cp;
                }
            }
        }

        if (ready > 0) {
            struct input_event ev;
            while (read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type != EV_KEY || (ev.value != 1 && ev.value != 0)) continue;
                start = now_ms_kb();
                const char *const(*layout)[MAXCOLS] = lang ? layout_ru : layout_en;
                int len = row_len(layout[row]);

                if (ev.code == KEY_CODE_UP && ev.value == 1) {
                    if (col + 1 < len) {
                        col++;
                    } else {
                        row = (row + 1) % ROWS;
                        col = 0;
                    }
                    btn_lock = 1;
                    kb_read_yp(psh, &last_y, &last_p);
                    dirty = 1;
                } else if (ev.code == KEY_CODE_DOWN && ev.value == 1) {
                    if (col > 0) {
                        col--;
                    } else {
                        row = (row + ROWS - 1) % ROWS;
                        col = row_len(layout[row]) - 1;
                    }
                    btn_lock = 1;
                    kb_read_yp(psh, &last_y, &last_p);
                    dirty = 1;
                } else if (ev.code == KEY_CODE_ALT && ev.value == 1) {
                    static int64_t last_alt = 0;
                    int64_t tnow = now_ms_kb();
                    if (last_alt > 0 && tnow - last_alt < 400) {
                        last_alt = 0;
                        done = 0; /* 2x ALT closes keyboard immediately */
                    } else {
                        last_alt = tnow;
                        /* 1x ALT: recenter BOTH dpgdc screen AND keyboard head-aim to center */
                        int rfd = open("/tmp/pose_recenter", O_WRONLY | O_CREAT, 0644);
                        if (rfd >= 0) close(rfd);
                        if (kb_read_yp(psh, &yaw0, &pitch0)) {
                            last_y = yaw0; last_p = pitch0;
                            sm_dy = 0.0; sm_dp = 0.0;
                            btn_lock = 0;
                            row = ROWS / 2;
                            col = row_len(layout[row]) / 2;
                            cur_nx = 0.5; cur_ny = 0.5;
                        } else {
                            row = (row + 1) % ROWS;
                            int nlen = row_len(layout[row]);
                            if (col >= nlen) col = nlen - 1;
                        }
                        dirty = 1;
                    }
                } else if (ev.code == KEY_CODE_MODE && ev.value == 1) {
                    const char *g = layout[row][col];
                    if (row == ROWS - 1) {
                        if (!strcmp(g, "SP")) append(text, " ");
                        else if (!strcmp(g, "DEL")) drop_last(text);
                        else if (!strcmp(g, "OK")) done = 1;
                        else if (!strcmp(g, "ESC")) done = 0;
                        else { lang = !lang; col = 0; }
                    } else {
                        append(text, g);
                    }
                    dirty = 1;
                }
            }
        }

        /* самозакрытие: 45 секунд без нажатий */
        if (now_ms_kb() - start > 45000) {
            done = 0;
        }

        if (done >= 0) {
            unlink("/tmp/anchor_lock");
            if (psh) munmap(psh, 4096);
            if (done == 1) {
                size_t len = strlen(text);
                if (len >= out_sz) len = out_sz - 1;
                memcpy(out, text, len);
                out[len] = '\0';
            }
            return done;
        }
        if (dirty) {
            draw_keyboard(d, lang, row, col, title, text, cur_nx, cur_ny);
            osd_present_band(d, kb_band_top, d->height);
        }
    }
}
