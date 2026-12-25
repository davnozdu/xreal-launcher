/* Walks through Settings and the DP Menu with the real key loop and a made-up clock. */
#include <assert.h>
#include <poll.h>
#include <stdlib.h>
#include <unistd.h>
#include "linux/input.h"
#include "menu_buttons.h"
#include "menu_pages.h"
static int64_t clk; static int toggled, adjusted, tuned, draws; static struct pager last;
static struct { int at, code, value; } q[64]; static int qn, qi;
static int64_t hw_now_ms(void) { return clk; }
static int temp_now(void) { return 50; }
static const char *item_label(int id) { return "x"; }
static int item_value(int id, char *o, size_t n) { snprintf(o, n, "v"); return -1; }
static void row_toggle(int id) { toggled = id; }
static void adjust_row(int id, int delta) { adjusted = delta * 100 + id; }
static void depth_tune(struct osd *d, int fd, int alt) { tuned++; }
int osd_present_t(struct osd *d) { draws++; return 0; }
static int t_poll(struct pollfd *p, int n, int ms) { p->revents = 0;
    if (qi < qn && q[qi].at <= clk + ms) { if (q[qi].at > clk) clk = q[qi].at; return 1; } clk += ms; return 0; }
static ssize_t t_read(int fd, struct input_event *e, size_t n) {
    if (qi >= qn || q[qi].at > clk) return -1;
    memset(e, 0, sizeof *e); e->type = EV_KEY; e->code = q[qi].code; e->value = q[qi].value; qi++; return sizeof *e; }
#define poll t_poll
#define read(a, b, c) t_read(a, (void *)(b), c)
#define osd_present osd_present_t
#define ITEM_IS_SWITCH(id) ((id) > 2 && (id) != 6 && (id) != 7 && (id) != 16)
#include "nav.inc"
static uint32_t px[1024 * 800]; static int t0;
static void begin(void) { qn = qi = 0; t0 = 1000; clk = 0; toggled = adjusted = -1; tuned = 0; }
static void key(int code, int hold) { q[qn].at = t0; q[qn].code = code; q[qn++].value = 1;
    q[qn].at = t0 + hold; q[qn].code = code; q[qn++].value = 0; t0 += hold + 700; }
static int run(struct pager *p, int dp) { struct osd d; memset(&d, 0, sizeof d);
    d.width = 1024; d.height = 800; d.headless = d.num_buffers = 1; d.cached_pixels[0] = px;
    *p = (struct pager){.title = "T", .dp = dp, .page = -1}; return pager_run(&d, 3, KEY_CODE_ALT, p); }
int main(void) {
    struct pager p;
    for (int dp = 0; dp < 2; dp++) {
        begin(); key(KEY_CODE_ALT, 50); key(KEY_CODE_DOWN, 50); key(KEY_CODE_MODE, 50);      /* Picture -> Auto Brightness */
        assert(!run(&p, dp) && p.page == 0 && toggled == 10);
        begin(); key(KEY_CODE_ALT, 50); key(KEY_CODE_ALT, 50); key(KEY_CODE_UP, 50);          /* edit Brightness, + = more */
        assert(!run(&p, dp) && p.edit && adjusted == 100);
        begin(); key(KEY_CODE_ALT, 50); key(KEY_CODE_ALT, 50); key(KEY_CODE_MODE, 2500);      /* a long hold is ONE step back */
        run(&p, dp); assert(p.page == 0 && !p.edit);
        begin(); key(KEY_CODE_DOWN, 50); key(KEY_CODE_ALT, 50); key(KEY_CODE_MODE, 1500);
        run(&p, dp); assert(p.page == -1 && p.row == 1);
        begin(); key(KEY_CODE_MODE, 1500); run(&p, dp); assert(clk < 5000);                   /* on the first page: closes */
        begin(); run(&p, dp); assert(clk >= MENU_IDLE_MS && clk < MENU_IDLE_MS + 200);
    }
    begin(); key(KEY_CODE_UP, 50); key(KEY_CODE_ALT, 50); assert(run(&p, 1) == 1);            /* last row = Exit to Launcher */
    begin(); key(KEY_CODE_UP, 50); key(KEY_CODE_ALT, 50); assert(run(&p, 0) == 0 && p.page == PAGE_COUNT - 1);
    puts("menu_nav: ok");
}
