/* Portal: a grid of cards with pictures, drawn by the launcher itself.
 *
 * The cards come from PORTAL_DIR/cards.tsv and the pictures from PORTAL_DIR, so
 * the whole catalogue can be refreshed by copying files onto the glasses - no
 * rebuild, no browser, no extra memory. Choosing a card returns an action that
 * the launcher executes (video -> the player, url -> the browser, app -> a
 * command line). */

#include "portal.h"

#include "keyboard.h"
#include "keys.h"

#include <fcntl.h>
#include <linux/input.h>
#include <stdarg.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PORTAL_DIR "/usrdata/opt/var/portal"
#define CARDS_PATH PORTAL_DIR "/cards.tsv"
#define MAX_CARDS 64
#define CACHE_SLOTS 6

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_PNM
#define STBI_NO_PSD
#define STBI_NO_TGA
#define STBI_NO_GIF
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wall"
#pragma clang diagnostic ignored "-Wextra"
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wmissing-prototypes"
#pragma clang diagnostic ignored "-Wcast-qual"
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#pragma clang diagnostic ignored "-Wunused-but-set-variable"
#pragma clang diagnostic ignored "-Wcomma"
#include "stb_image.h"
#pragma clang diagnostic pop

struct card {
    char title[80];
    char sub[64];
    char action[220];
    char img[96];
};

struct thumb {
    int card;
    int w, h;
    uint16_t *px;
};

/* Пишем в тот же лог, что и лаунчер: stdout у демона уходит в /dev/null. */
static void plog(const char *fmt, ...) {
    va_list ap;
    FILE *f = fopen("/usrdata/opt/var/log/launcher.log", "a");
    if (!f) return;
    fprintf(f, "[portal] ");
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

static int visible[MAX_CARDS];
static int visible_count;
static char query[64];

/* Строчная буква для ASCII и русской части (U+0410..U+042F -> U+0430..U+044F). */
static unsigned lower_cp(unsigned cp) {
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    if (cp >= 0x0410 && cp <= 0x042F) return cp + 32;
    if (cp == 0x0401) return 0x0451;
    return cp;
}

static unsigned next_cp(const char **p) {
    const unsigned char *s = (const unsigned char *)*p;
    unsigned cp = *s++;
    if (cp >= 0x80) {
        int extra = 0;
        if ((cp & 0xe0) == 0xc0) { cp &= 0x1f; extra = 1; }
        else if ((cp & 0xf0) == 0xe0) { cp &= 0x0f; extra = 2; }
        else if ((cp & 0xf8) == 0xf0) { cp &= 0x07; extra = 3; }
        else cp = '?';
        while (extra-- > 0 && (*s & 0xc0) == 0x80) cp = (cp << 6) | (*s++ & 0x3f);
    }
    *p = (const char *)s;
    return cp;
}

static int contains_ci(const char *hay, const char *needle) {
    if (!needle[0]) return 1;
    const char *h = hay;
    while (*h) {
        const char *a = h, *b = needle;
        int ok = 1;
        while (*b) {
            unsigned ca = next_cp(&a), cb = next_cp(&b);
            if (!ca) { ok = 0; break; }
            if (lower_cp(ca) != lower_cp(cb)) { ok = 0; break; }
        }
        if (ok) return 1;
        const char *skip = h;
        next_cp(&skip);
        h = skip;
    }
    return 0;
}

static void rebuild_visible(int count) {
    visible_count = 0;
    for (int i = 0; i < count; i++) {
        if (!query[0] || contains_ci(cards[i].title, query) || contains_ci(cards[i].sub, query)) {
            visible[visible_count++] = i;
        }
    }
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static struct card cards[MAX_CARDS];
static struct thumb cache[CACHE_SLOTS];

/* ---------------------------------------------------------------- helpers */

static void copy_field(char *dst, size_t size, const char *src) {
    if (size == 0) return;
    size_t len = strlen(src);
    if (len >= size) len = size - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static int cards_load(void) {
    FILE *f = fopen(CARDS_PATH, "r");
    if (!f) return 0;

    char line[640];
    int count = 0;
    while (count < MAX_CARDS && fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0 || line[0] == '#') continue;

        char *field[4] = {line, NULL, NULL, NULL};
        int n = 1;
        for (char *p = line; *p && n < 4; p++) {
            if (*p == '\t') {
                *p = '\0';
                field[n++] = p + 1;
            }
        }
        if (n < 3) continue;

        struct card *c = &cards[count];
        memset(c, 0, sizeof(*c));
        copy_field(c->title, sizeof(c->title), field[0]);
        copy_field(c->sub, sizeof(c->sub), field[1]);
        copy_field(c->action, sizeof(c->action), field[2]);
        if (n > 3) copy_field(c->img, sizeof(c->img), field[3]);
        if (!c->title[0]) continue;
        count++;
    }
    fclose(f);
    return count;
}

static unsigned char *read_all(const char *path, int *len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    size_t cap = 256 * 1024, used = 0;
    unsigned char *buf = malloc(cap);
    if (!buf) {
        close(fd);
        return NULL;
    }
    for (;;) {
        if (used == cap) {
            size_t next = cap * 2;
            unsigned char *tmp = realloc(buf, next);
            if (!tmp) {
                free(buf);
                close(fd);
                return NULL;
            }
            buf = tmp;
            cap = next;
        }
        ssize_t n = read(fd, buf + used, cap - used);
        if (n < 0) {
            free(buf);
            close(fd);
            return NULL;
        }
        if (n == 0) break;
        used += (size_t)n;
        if (used > 24u * 1024u * 1024u) break;
    }
    close(fd);
    *len = (int)used;
    return buf;
}

/* Decodes the picture and letterboxes it into dw x dh RGB565. */
static uint16_t *thumb_decode(const char *path, int dw, int dh) {
    int len = 0;
    unsigned char *buf = read_all(path, &len);
    if (!buf) return NULL;

    int w = 0, h = 0, comp = 0;
    unsigned char *rgba = stbi_load_from_memory(buf, len, &w, &h, &comp, 3);
    free(buf);
    if (!rgba || w <= 0 || h <= 0) {
        if (rgba) stbi_image_free(rgba);
        return NULL;
    }

    uint16_t *out = calloc((size_t)dw * (size_t)dh, sizeof(uint16_t));
    if (!out) {
        stbi_image_free(rgba);
        return NULL;
    }

    /* cover: fill the box, crop the overflow so cards never show bars */
    int sw = w, sh = h;
    if ((long)w * dh > (long)h * dw) sw = (int)((long)h * dw / dh);   /* too wide */
    else sh = (int)((long)w * dh / dw);
    if (sw < 1) sw = 1;
    if (sh < 1) sh = 1;
    int ox = (w - sw) / 2, oy = (h - sh) / 2;

    for (int y = 0; y < dh; y++) {
        int sy = oy + (int)((long)y * sh / dh);
        if (sy >= h) sy = h - 1;
        const unsigned char *row = rgba + (size_t)sy * (size_t)w * 3;
        uint16_t *dst = out + (size_t)y * (size_t)dw;
        for (int x = 0; x < dw; x++) {
            int sx = ox + (int)((long)x * sw / dw);
            if (sx >= w) sx = w - 1;
            const unsigned char *p = row + (size_t)sx * 3;
            dst[x] = (uint16_t)(((p[0] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[2] >> 3));
        }
    }
    stbi_image_free(rgba);
    return out;
}

static struct thumb *thumb_for(int index, int cw, int ch) {
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (cache[i].px && cache[i].card == index && cache[i].w == cw && cache[i].h == ch) return &cache[i];
    }
    /* reuse the first empty slot, otherwise the oldest one */
    int slot = -1;
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (!cache[i].px) {
            slot = i;
            break;
        }
    }
    if (slot < 0) slot = 0;
    if (cache[slot].px) {
        free(cache[slot].px);
        cache[slot].px = NULL;
    }

    char path[256];
    snprintf(path, sizeof(path), "%s/%s", PORTAL_DIR, cards[index].img);
    uint16_t *px = cards[index].img[0] ? thumb_decode(path, cw, ch) : NULL;
    cache[slot].card = index;
    cache[slot].w = cw;
    cache[slot].h = ch;
    cache[slot].px = px;
    return &cache[slot];
}

static void cache_reset(void) {
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (cache[i].px) free(cache[i].px);
        cache[i].px = NULL;
        cache[i].card = -1;
    }
}

/* ------------------------------------------------------------------- draw */

struct layout {
    int cols, rows, per_page;
    int x0, y0, cw, ch, gap, title_h;
};

static struct layout make_layout(struct osd *d) {
    struct layout l;
    l.cols = 3;
    l.rows = 2;
    l.per_page = l.cols * l.rows;
    l.gap = d->width / 48;
    l.x0 = d->width / 24;
    l.y0 = d->height / 18;
    l.cw = (d->width - 2 * l.x0 - (l.cols - 1) * l.gap) / l.cols;
    int top = l.y0 + d->height / 14;                 /* header / breadcrumbs */
    int bottom = d->height - l.y0;
    l.ch = (bottom - top - (l.rows - 1) * l.gap) / l.rows;
    l.title_h = l.ch / 4;
    return l;
}

static void draw_portal(struct osd *d, int cursor) {
    struct layout l = make_layout(d);
    osd_box(d, 0, 0, d->width, d->height, 8, 8, 12);

    /* header: title, counter, search chip */
    osd_box(d, 0, 0, d->width, d->height / 14, 22, 26, 38);
    osd_text(d, l.x0, (d->height / 14 - 16) / 2, "PORTAL", 2, 12);

    int chip_w = d->width / 5;
    int chip_h = d->height / 20;
    int chip_x = d->width - l.x0 - chip_w;
    int chip_y = (d->height / 14 - chip_h) / 2;
    int search_sel = (cursor < 0);
    osd_box(d, chip_x, chip_y, chip_w, chip_h,
            search_sel ? 120 : 40, search_sel ? 170 : 44, search_sel ? 240 : 60);
    if (query[0]) {
        char line[96];
        snprintf(line, sizeof(line), "SEARCH: %s", query);
        osd_text(d, chip_x + 14, chip_y + (chip_h - 16) / 2, line, 2, chip_w / 18 - 1);
    } else {
        osd_text(d, chip_x + 14, chip_y + (chip_h - 16) / 2, "SEARCH", 2, 12);
    }

    char page[64];
    int pages = visible_count > 0 ? (visible_count + l.per_page - 1) / l.per_page : 1;
    int cur_page = (cursor >= 0 && visible_count > 0) ? cursor / l.per_page + 1 : 1;
    snprintf(page, sizeof(page), "%d/%d   %d cards", cur_page, pages, visible_count);
    osd_text(d, chip_x - 20 - (int)strlen(page) * 18, (d->height / 14 - 16) / 2, page, 2, 40);

    if (visible_count == 0) {
        osd_text(d, l.x0, d->height / 3, "NO CARDS", 3, 12);
        osd_text(d, l.x0, d->height / 3 + 40,
                 query[0] ? "nothing matches the search" : "cards.tsv is missing or empty", 2, 48);
        osd_text(d, l.x0, d->height / 3 + 70, PORTAL_DIR, 2, 48);
    }

    int page_start = cursor >= 0 ? (cursor / l.per_page) * l.per_page : 0;
    for (int i = 0; i < l.per_page; i++) {
        int slot = page_start + i;
        if (slot >= visible_count) break;
        int index = visible[slot];
        int col = i % l.cols, row = i / l.cols;
        int x = l.x0 + col * (l.cw + l.gap);
        int y = l.y0 + d->height / 14 + row * (l.ch + l.gap);
        int selected = (slot == cursor);

        osd_box(d, x - 4, y - 4, l.cw + 8, l.ch + 8,
                selected ? 120 : 34, selected ? 170 : 38, selected ? 240 : 44);

        struct thumb *t = thumb_for(index, l.cw, l.ch - l.title_h);
        if (t && t->px) {
            osd_blit_565(d, x, y, l.cw, l.ch - l.title_h, t->px, t->w, t->h);
        } else {
            /* placeholder: first letter on a coloured tile */
            int r = 40 + (index * 53) % 90, g = 40 + (index * 97) % 90, b = 50 + (index * 31) % 90;
            osd_box(d, x, y, l.cw, l.ch - l.title_h, r, g, b);
            const char *title = cards[index].title;
            char first[8];
            size_t n = 1;
            if ((unsigned char)title[0] >= 0x80) {
                while (title[n] && ((unsigned char)title[n] & 0xc0) == 0x80) n++;
            }
            if (n >= sizeof(first)) n = sizeof(first) - 1;
            memcpy(first, title, n);
            first[n] = '\0';
            osd_text(d, x + l.cw / 2 - 6 * 6 * (int)n, y + (l.ch - l.title_h) / 2 - 48, first, 6, 2);
        }

        int ty = y + l.ch - l.title_h;
        osd_box(d, x, ty, l.cw, l.title_h, selected ? 50 : 26, selected ? 58 : 28, selected ? 74 : 34);
        int scale = l.title_h > 90 ? 3 : 2;
        int max_chars = l.cw / (9 * scale);
        osd_text(d, x + l.cw / 32, ty + l.title_h / 5, cards[index].title, scale, max_chars);
        if (cards[index].sub[0]) {
            osd_text(d, x + l.cw / 32, ty + l.title_h / 5 + 8 * scale + 10, cards[index].sub, 2, l.cw / 18);
        }
    }

    osd_box(d, 0, d->height - d->height / 22, d->width, d->height / 22, 22, 26, 38);
    osd_text(d, l.x0, d->height - d->height / 22 + (d->height / 22 - 16) / 2,
             "+/- move    ALT open    SEARCH on the chip    2x ALT close", 2, 0);
}

/* ------------------------------------------------------------------- main */

int portal_render(struct osd *d, int cursor) {
    int count = cards_load();
    cache_reset();
    rebuild_visible(count);
    if (cursor >= visible_count) cursor = 0;
    draw_portal(d, cursor);
    plog("render: cards=%d visible=%d cursor=%d query='%s'", count, visible_count, cursor, query);
    return count;
}

int portal_screen(struct osd *d, int kfd, char *action, __SIZE_TYPE__ action_sz) {
    if (action && action_sz) action[0] = '\0';
    int count = cards_load();
    int cursor = 0;
    int result = 0;
    cache_reset();
    rebuild_visible(count);

    plog("cards=%d visible=%d from %s", count, visible_count, CARDS_PATH);

    draw_portal(d, cursor);
    osd_present(d);

    int alt_taps = 0;
    int64_t alt_deadline = 0;
    int64_t last_event = now_ms();

    while (1) {
        struct pollfd p = {.fd = kfd, .events = POLLIN};
        int ready = poll(&p, 1, 250);
        int dirty = 0;

        /* страховка: если устройство отдано другому процессу, страница не должна
         * висеть с мёртвыми кнопками - уходим по простою */
        if (now_ms() - last_event > 30000) {
            plog("no key events for 30 s, closing");
            goto done;
        }

        if (ready > 0) {
            struct input_event ev;
            while (read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type != EV_KEY) continue;
                last_event = now_ms();
                plog("key %d value %d cursor=%d", ev.code, ev.value, cursor);

                if (ev.code == KEY_CODE_MODE && ev.value == 1) {
                    if (cursor < 0) {
                        /* search chip -> on-screen keyboard */
                        char text[64];
                        copy_field(text, sizeof(text), query);
                        if (keyboard_run(d, kfd, "SEARCH", text, text, sizeof(text))) {
                            copy_field(query, sizeof(query), text);
                            rebuild_visible(count);
                            cursor = visible_count > 0 ? 0 : -1;
                        }
                        dirty = 1;
                    } else if (visible_count > 0) {
                        int index = visible[cursor];
                        if (cards[index].action[0]) {
                            copy_field(action, (size_t)action_sz, cards[index].action);
                            result = 1;
                            goto done;
                        }
                    }
                } else if (ev.code == KEY_CODE_ALT) {
                    if (ev.value == 1) {
                        alt_taps++;
                        alt_deadline = now_ms() + 400;
                    }
                } else if (ev.code == KEY_CODE_UP && ev.value == 1) {
                    if (visible_count > 0) cursor = (cursor + 1 >= visible_count) ? -1 : cursor + 1;
                    else cursor = -1;
                    dirty = 1;
                } else if (ev.code == KEY_CODE_DOWN && ev.value == 1) {
                    cursor = (cursor - 1 < -1) ? (visible_count > 0 ? visible_count - 1 : -1) : cursor - 1;
                    dirty = 1;
                }
            }
        }

        if (alt_taps > 0 && now_ms() >= alt_deadline) {
            if (alt_taps == 1 && cursor >= 0 && visible_count > 0) {
                int index = visible[cursor];
                if (cards[index].action[0]) {
                    copy_field(action, (size_t)action_sz, cards[index].action);
                    result = 1;
                    goto done;
                }
            }
            if (alt_taps >= 2) goto done;
            alt_taps = 0;
        }

        if (dirty) {
            draw_portal(d, cursor);
            osd_present(d);
        }
    }

done:
    cache_reset();
    return result;
}
