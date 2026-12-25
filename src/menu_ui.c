#include "menu_ui.h"

#include <stdio.h>
#include <string.h>

static int glyphs(const char *s) {
    int n = 0;
    for (; *s; s++) n += ((unsigned char)*s & 0xc0) != 0x80;
    return n;
}

/* text 8x8 cells, one empty column of the same scale between letters */
int ui_text_w(const char *s, int scale) {
    int n = glyphs(s);
    return n ? n * 9 * scale - scale : 0;
}

/* text cut to `width` pixels, ".." shows that something is missing */
static void text_fit(struct osd *d, int x, int y, const char *s, int scale, int width) {
    int max = (width + scale) / (9 * scale);
    if (max < 1) return;
    if (glyphs(s) <= max) { osd_text(d, x, y, s, scale, 0); return; }
    if (max < 3) { osd_text(d, x, y, s, scale, max); return; }
    osd_text(d, x, y, s, scale, max - 2);
    osd_text(d, x + (max - 2) * 9 * scale, y, "..", scale, 0);
}

void ui_header(struct osd *d, int x, int y, int w, const char *title, const char *right) {
    int rw = right ? ui_text_w(right, 2) : 0;
    osd_box(d, x, y, w, UI_TITLE_H, 22, 32, 46);
    osd_box(d, x, y, 10, UI_TITLE_H, 80, 210, 255);
    text_fit(d, x + 40, y + (UI_TITLE_H - 32) / 2, title, 4, w - 80 - (rw ? rw + 20 : 0));
    if (rw) osd_text(d, x + w - 40 - rw, y + (UI_TITLE_H - 16) / 2, right, 2, 0);
}

void ui_footer(struct osd *d, int x, int y, int w, const char *text) {
    osd_fill(d, x, y, w, UI_FOOT_H, 26);
    text_fit(d, x + 40, y + (UI_FOOT_H - 16) / 2, text, 2, w - 80);
}

struct ui_card ui_card(struct osd *d, int rows, const char *title, const char *right, const char *footer) {
    struct ui_card c;
    c.w = d->width - 24 < UI_W ? d->width - 24 : UI_W;
    c.h = UI_TITLE_H + UI_PAD + rows * UI_ROW_H + UI_PAD + UI_FOOT_H;
    c.x = (d->width - c.w) / 2;
    c.y = (d->height - c.h) / 2;
    osd_fill(d, c.x - 3, c.y - 3, c.w + 6, c.h + 6, 60);
    osd_fill(d, c.x, c.y, c.w, c.h, 12);
    ui_header(d, c.x, c.y, c.w, title, right);
    ui_footer(d, c.x, c.y + c.h - UI_FOOT_H, c.w, footer);
    return c;
}

void ui_row(struct osd *d, const struct ui_card *c, int row, enum ui_state state,
            const char *label, const char *value, int value_scale, int bar) {
    int y = c->y + UI_TITLE_H + UI_PAD + row * UI_ROW_H;
    int vw = ui_text_w(value, value_scale), room = c->w - 80 - (vw ? vw + 24 : 0);
    if (state != UI_PLAIN) {
        if (state == UI_EDIT) osd_box(d, c->x + 14, y + 2, c->w - 28, UI_ROW_H - 4, 36, 78, 118);
        else osd_box(d, c->x + 14, y + 2, c->w - 28, UI_ROW_H - 4, 38, 52, 70);
        osd_box(d, c->x + 14, y + 2, 6, UI_ROW_H - 4, 80, 210, 255);
    }
    if (bar >= 0) {
        int bx = c->x + c->w - 520, by = y + (UI_ROW_H - 22) / 2, bw = 270;
        if (bar > 100) bar = 100;
        osd_fill(d, bx, by, bw, 22, 40);
        if (state == UI_EDIT) osd_box(d, bx + 2, by + 2, (bw - 4) * bar / 100, 18, 80, 210, 255);
        else osd_fill(d, bx + 2, by + 2, (bw - 4) * bar / 100, 18, 170);
        room = c->w - 520 - 60;
    }
    text_fit(d, c->x + 40, y + (UI_ROW_H - 24) / 2, label, 3, room);
    osd_text(d, c->x + c->w - 40 - vw, y + (UI_ROW_H - 8 * value_scale) / 2, value, value_scale, 0);
}

void ui_message(struct osd *d, const char *title, const char *text, const char *footer) {
    enum { STEP = 44, ROWS = 7 };
    osd_fill(d, 0, 0, d->width, d->height, 4);
    struct ui_card c = ui_card(d, ROWS, title, NULL, footer);
    int max = (c.w - 80) / 18, y = c.y + UI_TITLE_H + UI_PAD + 12;
    int bottom = c.y + c.h - UI_FOOT_H - 16;
    while (*text && y <= bottom) {
        char line[256];
        size_t len = strcspn(text, "\n"), use = 0;
        int n = 0;
        while (use < len && use < sizeof line - 5 && n < max) {     /* whole UTF-8 letters */
            use++;
            while (use < len && ((unsigned char)text[use] & 0xc0) == 0x80) use++;
            n++;
        }
        if (use < len) {                                            /* wrap at a space if there is one */
            size_t sp = use;
            while (sp > 0 && text[sp] != ' ') sp--;
            if (sp > 0) use = sp;
        }
        memcpy(line, text, use);
        line[use] = '\0';
        osd_text(d, c.x + 40, y, line, 2, 0);
        y += STEP;
        text += use;
        if (*text == '\n') text++;
        else while (*text == ' ') text++;
    }
}
