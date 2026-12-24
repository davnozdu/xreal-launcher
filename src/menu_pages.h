/* Settings / DP menu: a few sections first, then at most nine large rows, instead of one long list
 * that ran to the edges of the view. No I/O here: the includer supplies item_label() and
 * item_value(), so tests/menu_pages.c can draw every page on a computer. */
#ifndef XREAL_MENU_PAGES_H
#define XREAL_MENU_PAGES_H
#include <stdio.h>
#include <string.h>
#include "osd.h"

enum { ITEM_BACK = -2, ITEM_EXIT = -1, PAGE_MAX_ROWS = 10, PAGE_W = 1120, PAGE_ROW_H = 58 };

struct menu_section {
    const char *name;
    signed char hint;                   /* item whose value is shown next to the name, -1 = none */
    signed char n, ids[PAGE_MAX_ROWS];
};

static const struct menu_section k_set_pages[] = {
    {"Picture", 8, 9, {0, 10, 1, 8, 9, 22, 11, 26, 24}},
    {"Screen", 5, 7, {5, 30, 7, 6, 25, 29, 17}},
    {"3D", 19, 3, {19, 20, 21}},
    {"Sound", 2, 2, {2, 18}},
    {"System", 23, 5, {23, 4, 3, 12, 13}},
};
static const struct menu_section k_dp_pages[] = {
    {"Picture", 8, 8, {0, 10, 1, 8, 9, 22, 11, 26}},
    {"Screen", 5, 9, {5, 30, 7, 6, 25, 29, 28, 27, 17}},
    {"3D", 15, 5, {15, 16, 19, 20, 21}},
    {"Sound & Keys", 18, 3, {2, 18, 14}},
    {"System", 23, 1, {23}},
};
#define PAGE_COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

struct pager {
    const char *title;
    const struct menu_section *pages;
    int n, has_exit;                    /* has_exit: "Exit to Launcher" closes the first page */
    int page, row, edit;                /* page -1 = list of sections */
};

static const char *item_label(int id);
static int item_value(int id, char *out, size_t size);  /* returns the bar in %, -1 = no bar */

static int pager_rows(const struct pager *p) {
    return p->page < 0 ? p->n + p->has_exit : p->pages[p->page].n + 1;
}
/* item under the cursor; on the first page only ITEM_EXIT is an item, sections are >= 100 */
static int pager_item(const struct pager *p, int row) {
    if (p->page < 0) return row < p->n ? 100 + row : ITEM_EXIT;
    return row < p->pages[p->page].n ? p->pages[p->page].ids[row] : ITEM_BACK;
}
static void pager_move(struct pager *p, int delta) {
    int n = pager_rows(p);
    p->row = (p->row + n + delta) % n;
}
/* one step up: editing -> row -> sections; returns 1 when the menu must close */
static int pager_back(struct pager *p) {
    if (p->edit) { p->edit = 0; return 0; }
    if (p->page < 0) return 1;
    p->row = p->page;
    p->page = -1;
    return 0;
}

/* text 8x8 cells, one empty column of the same scale between letters */
static int text_w(const char *s, int scale) { return (int)strlen(s) * 9 * scale - scale; }

/* the DP menu lies on a 1024x800 layer, Settings on the whole 1920x1080 screen */
static int page_w(int surface_w) { return surface_w - 24 < PAGE_W ? surface_w - 24 : PAGE_W; }

static void draw_pager(struct osd *d, const struct pager *p) {
    int rows = pager_rows(p), title_h = 76, foot_h = 50, pad = 14;
    int pw = page_w(d->width), ph = title_h + pad + rows * PAGE_ROW_H + pad + foot_h;
    int px = (d->width - pw) / 2, py = (d->height - ph) / 2;
    char title[48], v[32];

    osd_fill(d, px - 3, py - 3, pw + 6, ph + 6, 60);
    osd_fill(d, px, py, pw, ph, 12);
    osd_box(d, px, py, pw, title_h, 22, 32, 46);
    osd_box(d, px, py, 10, title_h, 80, 210, 255);
    if (p->page < 0) snprintf(title, sizeof title, "%s", p->title);
    else snprintf(title, sizeof title, "%s", p->pages[p->page].name);
    osd_text(d, px + 40, py + (title_h - 32) / 2, title, 4, 0);
    if (p->page >= 0) {
        snprintf(v, sizeof v, "%d / %d", p->page + 1, p->n);
        osd_text(d, px + pw - 40 - text_w(v, 2), py + (title_h - 16) / 2, v, 2, 0);
    }

    for (int i = 0; i < rows; i++) {
        int y = py + title_h + pad + i * PAGE_ROW_H, id = pager_item(p, i), bar = -1, scale = 3;
        const char *label = id >= 100 ? p->pages[id - 100].name :
                            id == ITEM_BACK ? "Back" : id == ITEM_EXIT ? "Exit to Launcher" : item_label(id);
        if (i == p->row) {
            if (p->edit) osd_box(d, px + 14, y + 2, pw - 28, PAGE_ROW_H - 4, 36, 78, 118);
            else osd_box(d, px + 14, y + 2, pw - 28, PAGE_ROW_H - 4, 38, 52, 70);
            osd_box(d, px + 14, y + 2, 6, PAGE_ROW_H - 4, 80, 210, 255);
        }
        osd_text(d, px + 40, y + (PAGE_ROW_H - 24) / 2, label, 3, 0);
        v[0] = '\0';
        if (id >= 100) {
            int hint = p->pages[id - 100].hint;
            if (hint >= 0) item_value(hint, v, sizeof v);
            scale = 2;
        } else if (id >= 0) bar = item_value(id, v, sizeof v);
        if (bar >= 0) {
            int bx = px + pw - 520, by = y + (PAGE_ROW_H - 22) / 2, bw = 270;
            if (bar > 100) bar = 100;
            osd_fill(d, bx, by, bw, 22, 40);
            if (i == p->row && p->edit) osd_box(d, bx + 2, by + 2, (bw - 4) * bar / 100, 18, 80, 210, 255);
            else osd_fill(d, bx + 2, by + 2, (bw - 4) * bar / 100, 18, 170);
        }
        osd_text(d, px + pw - 40 - text_w(v, scale), y + (PAGE_ROW_H - 8 * scale) / 2, v, scale, 0);
    }

    osd_fill(d, px, py + ph - foot_h, pw, foot_h, 26);
    osd_text(d, px + 40, py + ph - foot_h + (foot_h - 16) / 2,
             p->edit ? "+/- change   ALT = done" :
             p->page < 0 ? "+/- select   ALT = open   2xALT = close" :
                           "+/- select   ALT = change   2xALT = back", 2, 0);
}
#endif
