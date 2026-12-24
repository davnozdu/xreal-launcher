/* Draws every page of both menus on a computer and checks that nothing overlaps or leaves the card.
 * cc -Isrc tests/menu_pages.c && ./a.out OUTDIR   (osd functions are taken from src/osd.c by run) */
#include <assert.h>
#include <stdlib.h>
#include "osd_draw.inc"
#include "../src/menu_pages.h"
#include "menu_items.inc"
static uint32_t px[1920 * 1080];
static int W = 1920, H = 1080;     /* Settings: the whole screen; DP Menu: osd_open_dp(), 1024x800 */
static void shot(const struct pager *p, const char *dir, const char *name) {
    struct osd d; memset(&d, 0, sizeof d); d.headless = 1; d.width = W; d.height = H; d.num_buffers = 1; d.cached_pixels[0] = px;
    for (int i = 0; i < W * H; i++) px[i] = 0xff040404u;
    draw_pager(&d, p);
    int x0 = W, x1 = 0, y0 = H, y1 = 0;
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) if (px[y * W + x] != 0xff040404u) { if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
    printf("%-16s %dx%d rows %2d  x %d..%d  y %d..%d\n", name, W, H, pager_rows(p), x0, x1, y0, y1);
    assert(x0 > 0 && y0 > 0 && x1 < W - 1 && y1 < H - 1);      /* nothing cut off at the edges */
    char f[300]; snprintf(f, sizeof f, "%s/%s.ppm", dir, name); FILE *o = fopen(f, "wb"); fprintf(o, "P6 %d %d 255\n", W, H);
    for (int i = 0; i < W * H; i++) { fputc(px[i] >> 16, o); fputc(px[i] >> 8, o); fputc(px[i], o); } fclose(o);
}
static void all(struct pager p, const char *dir, const char *tag, const int *want, int nw) {
    int seen[31] = {0}; char n[40];
    snprintf(n, sizeof n, "%s-0", tag); shot(&p, dir, n);
    for (int k = 0; k < p.n; k++) {
        p.page = k; p.row = 0;
        for (int i = 0; i < p.pages[k].n; i++) {
            int id = p.pages[k].ids[i]; char v[32]; assert(id >= 0 && id < 31); assert(!seen[id]); seen[id] = 1;
            int bar = item_value(id, v, sizeof v), left = 40 + text_w(item_label(id), 3), pw = page_w(W), right = pw - 40 - text_w(v, 3);
            assert(bar >= 0 ? left + 20 < pw - 520 && right > pw - 520 + 270 + 10 : left + 20 < right);
        }
        assert(pager_item(&p, pager_rows(&p) - 1) == ITEM_BACK);
        if (k == 0) p.edit = 1;
        snprintf(n, sizeof n, "%s-%d", tag, k + 1); shot(&p, dir, n);
        if (k == 0) { assert(!pager_back(&p) && !p.edit && p.page == 0); }
        assert(!pager_back(&p) && p.page == -1 && p.row == k);
    }
    assert(pager_back(&p) == 1);
    for (int i = 0; i < nw; i++) assert(seen[want[i]]);
}
int main(int c, char **v) {
    static const int s[] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,17,19,20,21,22,23,24,25,26,30};      /* the old lists */
    static const int q[] = {15,16,17,8,9,5,6,7,14,0,10,1,11,18,19,20,21,22,23,28,27,25,29,26,30};
    const char *dir = c > 1 ? v[1] : ".";
    all((struct pager){.title = "Settings", .pages = k_set_pages, .n = PAGE_COUNT(k_set_pages), .page = -1}, dir, "set", s, 24);
    W = 1024; H = 800;
    all((struct pager){.title = "DP Menu", .pages = k_dp_pages, .n = PAGE_COUNT(k_dp_pages), .has_exit = 1, .page = -1}, dir, "dp", q, 25);
    puts("ok");
}
