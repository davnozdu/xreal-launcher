#ifndef XREAL_MENU_UI_H
#define XREAL_MENU_UI_H
#include "osd.h"

/* The one look of all launcher screens: launcher list, Settings, DP Menu, 3D tuning, status
 * pages; the Portal grid uses the same header, footer and colours. Draw nothing by hand. */
enum { UI_W = 1000, UI_ROW_H = 58, UI_TITLE_H = 76, UI_FOOT_H = 50, UI_PAD = 14, UI_MAX_ROWS = 10 };
enum ui_state { UI_PLAIN, UI_SELECTED, UI_EDIT };

struct ui_card { int x, y, w, h; };

int ui_text_w(const char *s, int scale);
void ui_header(struct osd *d, int x, int y, int w, const char *title, const char *right);
void ui_footer(struct osd *d, int x, int y, int w, const char *text);
/* centred card with room for `rows` rows */
struct ui_card ui_card(struct osd *d, int rows, const char *title, const char *right, const char *footer);
/* bar: 0..100, -1 = none; value_scale 3 = setting, 2 = note; a label that is too long is cut with ".." */
void ui_row(struct osd *d, const struct ui_card *c, int row, enum ui_state state,
            const char *label, const char *value, int value_scale, int bar);
/* whole screen: a card with text lines, long lines are wrapped */
void ui_message(struct osd *d, const char *title, const char *text, const char *footer);
#endif
