/* Settings / DP Menu: the same sections in both, at most nine rows + Back per page. No I/O here:
 * the includer supplies item_label() and item_value(), so tests/menu_pages.c can draw every page
 * on a computer. New options go into a section, never into one long list. */
#ifndef XREAL_MENU_PAGES_H
#define XREAL_MENU_PAGES_H
#include <stdio.h>
#include <string.h>
#include "menu_ui.h"

enum { ITEM_BACK = -2, ITEM_EXIT = -1, ITEM_COUNT = 33 };

struct menu_section {
    const char *name;
    signed char hint;                   /* item whose value is shown next to the name */
    signed char dp_only;                /* the last N ids work only over live DP: not in Settings */
    signed char n, ids[UI_MAX_ROWS];
};

static const struct menu_section k_pages[] = {
    {"Picture", 8, 0, 9, {0, 10, 1, 8, 9, 22, 11, 26, 24}},
    {"Screen", 5, 2, 9, {5, 30, 7, 6, 25, 29, 17, 28, 27}},
    {"3D", 15, 0, 5, {15, 16, 19, 20, 21}},
    {"Sound", 2, 0, 3, {2, 31, 18}},
    {"System", 23, 0, 7, {23, 14, 12, 13, 4, 3, 32}},
};
enum { PAGE_COUNT = sizeof k_pages / sizeof k_pages[0] };

struct pager {
    const char *title;
    int dp;                             /* DP Menu: DP-only rows and "Exit to Launcher" */
    int page, row, edit;                /* page -1 = list of sections */
};

static const char *item_label(int id);
static int item_value(int id, char *out, size_t size);  /* returns the bar in %, -1 = no bar */

static int page_items(const struct pager *p, int page) {
    return k_pages[page].n - (p->dp ? 0 : k_pages[page].dp_only);
}
static int pager_rows(const struct pager *p) {
    return p->page < 0 ? PAGE_COUNT + p->dp : page_items(p, p->page) + 1;
}
/* item under the cursor; on the first page only ITEM_EXIT is an item, sections are >= 100 */
static int pager_item(const struct pager *p, int row) {
    if (p->page < 0) return row < PAGE_COUNT ? 100 + row : ITEM_EXIT;
    return row < page_items(p, p->page) ? k_pages[p->page].ids[row] : ITEM_BACK;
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

static void draw_pager(struct osd *d, const struct pager *p) {
    int rows = pager_rows(p);
    char v[32] = "";
    if (p->page >= 0) snprintf(v, sizeof v, "%d / %d", p->page + 1, (int)PAGE_COUNT);
    struct ui_card c = ui_card(d, rows, p->page < 0 ? p->title : k_pages[p->page].name, v,
                               p->edit ? "+/- change   ALT = done" :
                               p->page < 0 ? "+/- select   ALT = open   2xALT = close" :
                                             "+/- select   ALT = change   2xALT = back");
    for (int i = 0; i < rows; i++) {
        int id = pager_item(p, i), bar = -1;
        const char *label = id >= 100 ? k_pages[id - 100].name :
                            id == ITEM_BACK ? "Back" : id == ITEM_EXIT ? "Exit to Launcher" : item_label(id);
        v[0] = '\0';
        if (id >= 100) item_value(k_pages[id - 100].hint, v, sizeof v);
        else if (id >= 0) bar = item_value(id, v, sizeof v);
        ui_row(d, &c, i, i != p->row ? UI_PLAIN : p->edit ? UI_EDIT : UI_SELECTED,
               label, v, id >= 100 ? 2 : 3, bar);
    }
}
#endif
