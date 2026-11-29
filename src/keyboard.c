/* On-screen keyboard for the temple buttons: Russian + English, no extra
 * hardware needed (the firmware has no Bluetooth and the USB port is a device
 * port, so a physical keyboard cannot be attached). */

#include "keyboard.h"

#include "keys.h"

#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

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

static void draw_keyboard(struct osd *d, int lang, int row, int col, const char *title, const char *text) {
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
}

void draw_keyboard_preview(struct osd *d, const char *title, const char *text) {
    osd_box(d, 0, 0, d->width, d->height, 8, 8, 12);
    osd_text(d, d->width / 40, d->height / 24, "keyboard preview: 25% of the screen", 2, 40);
    draw_keyboard(d, 0, 3, 0, title, text);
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
    int row = 0, col = 0;
    int64_t start = now_ms_kb();
    draw_keyboard(d, lang, row, col, title, text);
    osd_present(d);

    for (;;) {
        struct pollfd p = {.fd = kfd, .events = POLLIN};
        int ready = poll(&p, 1, 120);
        int dirty = 0;
        int done = -1;

        if (ready > 0) {
            struct input_event ev;
            while (read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type != EV_KEY || (ev.value != 1 && ev.value != 0)) continue;
                start = now_ms_kb();
                const char *const(*layout)[MAXCOLS] = lang ? layout_ru : layout_en;
                int len = row_len(layout[row]);

                if (ev.code == KEY_CODE_UP && ev.value == 1) {
                    col = (col + 1) % len;
                    dirty = 1;
                } else if (ev.code == KEY_CODE_DOWN && ev.value == 1) {
                    col = (col + len - 1) % len;
                    dirty = 1;
                } else if (ev.code == KEY_CODE_ALT && ev.value == 1) {
                    row = (row + 1) % ROWS;
                    int nlen = row_len(layout[row]);
                    if (col >= nlen) col = nlen - 1;
                    dirty = 1;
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
            if (done == 1) {
                size_t len = strlen(text);
                if (len >= out_sz) len = out_sz - 1;
                memcpy(out, text, len);
                out[len] = '\0';
            }
            return done;
        }
        if (dirty) {
            draw_keyboard(d, lang, row, col, title, text);
            osd_present(d);
        }
    }
}
