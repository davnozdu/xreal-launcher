/* Draws every menu screen on a computer; nothing may be cut off, overlap or be non-English.
 * Run through tests/menu_pages.py. */
#include <assert.h>
#include <stdlib.h>
#include <unistd.h>
#include "menu.h"
#include "menu_pages.h"
#include "portal.h"
#include "keyboard.h"
#include "keys.h"
#include "../dp/depth_controls.h"
#include "items.inc"
static int g_menu_lock;
#include "list.inc"
static uint32_t px[1920 * 1080];
static int W = 1920, H = 1080;     /* DP Menu: osd_open_dp(), 1024x800 */
static const char *dir;
static struct osd d;
int keyboard_run(struct osd *o, int k, const char *t, const char *i, char *out, __SIZE_TYPE__ n) { return 0; }
int osd_present(struct osd *o) { return 0; }
static int item_value(int id, char *o, size_t n) {      /* the widest value of every item */
    static const char *const t[ITEM_COUNT] = {"100%", "CLEAR", "100%", "OFF", "OFF", "ANCHOR", "3.0 s", "10.0 m", "READING",
        "OFF", "OFF", "FACTORY", "OFF", "OFF", "VOLUME", "TOP-BOTTOM", "+80 px", "AUTO (120)", "VIRTUAL 7.1", "BALANCED", "NEW 2.0",
        ">", "FACTORY", "55 / 58 C", "OFF", "OFF", "MEDIUM", "RIGHT", "21:9", "AUTO", "SOFT", "GLASSES", "OFF"};
    snprintf(o, n, "%s", t[id]);
    return id <= 2 || id == 6 || id == 7 || id == 16 ? 60 : -1;
}
static void start(void) {
    memset(&d, 0, sizeof d); d.headless = 1; d.width = W; d.height = H; d.num_buffers = 1; d.cached_pixels[0] = px;
    for (int i = 0; i < W * H; i++) px[i] = 0xff040404u;
}
static void save(const char *name, int card) {
    int x0 = W, x1 = 0, y0 = H, y1 = 0;
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) if (px[y * W + x] != 0xff040404u) {
        if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
    printf("%-12s x %d..%d y %d..%d\n", name, x0, x1, y0, y1);
    if (card) { assert(x0 > 0 && y0 > 0 && x1 < W - 1 && y1 < H - 1); assert(x1 - x0 + 1 == UI_W + 6); }
    char f[300]; snprintf(f, sizeof f, "%s/%s.ppm", dir, name); FILE *o = fopen(f, "wb"); fprintf(o, "P6 %d %d 255\n", W, H);
    for (int i = 0; i < W * H; i++) { fputc(px[i] >> 16, o); fputc(px[i] >> 8, o); fputc(px[i], o); } fclose(o);
}
static void row_fits(const char *label, const char *v, int bar) {
    int left = 40 + ui_text_w(label, 3), right = UI_W - 40 - ui_text_w(v, 3);
    for (const char *c = label; *c; c++) assert((unsigned char)*c < 0x80);
    if (bar >= 0) { assert(left + 20 <= UI_W - 520); assert(right >= UI_W - 520 + 270 + 10); }
    else assert(left + 24 <= right);
}
static void pages(struct pager p, const char *tag) {
    int seen[ITEM_COUNT] = {0}; char n[40], v[32];
    start(); draw_pager(&d, &p); snprintf(n, sizeof n, "%s-0", tag); save(n, 1);
    for (p.page = 0; p.page < PAGE_COUNT; p.page++) {
        assert(pager_rows(&p) <= UI_MAX_ROWS);
        for (int i = 0; i < page_items(&p, p.page); i++) {
            int id = pager_item(&p, i); assert(id >= 0 && id < ITEM_COUNT && !seen[id]); seen[id] = 1;
            int bar = item_value(id, v, sizeof v); row_fits(item_label(id), v, bar);
        }
        p.edit = p.page == 0;
        start(); draw_pager(&d, &p); snprintf(n, sizeof n, "%s-%d", tag, p.page + 1); save(n, 1);
    }
    for (int i = 0; i < ITEM_COUNT; i++) assert(seen[i] == (p.dp || (i != 27 && i != 28)));
}
static void tune(struct osd *d) {
    enum { RESET = DC_COUNT, BACK, ROWS };
    int v[DC_COUNT], row = 1, edit = 0, failed = 0; const char *state = "2D TO 3D IS OFF";
    for (int i = 0; i < DC_COUNT; i++) { v[i] = depth_ctl[i].def; row_fits(depth_ctl[i].label, i == DC_FILTER ? "STANDARD" : "125 px", i == DC_FILTER || i == DC_INVERT ? -1 : 0); }
    assert(ROWS <= UI_MAX_ROWS && 40 + ui_text_w(item_label(21), 4) + 20 < UI_W - 40 - ui_text_w(state, 2));
#include "tune.inc"
}
int main(int c, char **a) {
    dir = a[1];
    static struct app_entry app[12];
    static const char *const nm[12] = {"Settings", "AirMouse", "Files", "IPTV", "Network", "Plex", "Portal", "Steam Link", "Telegram",
                                       "Web Server", "An application with a name that is far too long for one row", "Enter to DP"};
    for (int i = 0; i < 12; i++) { strcpy(app[i].name, nm[i]); strcpy(app[i].kind, i == 0 || i == 1 || i == 11 ? "tool" : i == 4 || i == 9 ? "system" : "app"); }
    start(); draw_screen(&d, app, 12, 5); save("list", 1);
    start(); draw_screen(&d, app, 12, 11); save("list-end", 1);
    start(); draw_screen(&d, app, 0, 0); save("list-empty", 1);
    start(); ui_message(&d, "Web Server", "PORTAL  http://169.254.1.1:8080 (menu)\nFILES   /media_data  2143 MB free (manager off)\nSHELL   telnet 169.254.1.1 2223 (root)", "ALT = refresh   2xALT = back"); save("status", 1);
    start(); ui_message(&d, "No DP Signal", "The host sends no picture.\n\nCheck the cable and that the host sees the display, then try again.", "ALT = close"); save("no-dp", 1);
    char big[1024]; memset(big, 'x', sizeof big - 1); big[sizeof big - 1] = 0;      /* no spaces, too much text */
    start(); ui_message(&d, "Long", big, "ALT = back"); save("long", 1);
    start(); portal_render(&d, 0); save("portal", 0);
    pages((struct pager){.title = "Settings", .page = -1}, "set");
    start(); tune(&d); save("set-tune", 1);
    W = 1024; H = 800;
    pages((struct pager){.title = "DP Menu", .dp = 1, .page = -1}, "dp");
    start(); tune(&d); save("dp-tune", 1);
    puts("menu_pages: ok");
}
