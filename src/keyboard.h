#ifndef XREAL_KEYBOARD_H
#define XREAL_KEYBOARD_H

#include "osd.h"

/* On-screen keyboard for the four temple buttons.
 *
 *   "+" / "-"   move inside the current row (wraps)
 *   ALT         next row (wraps), keeps the column
 *   centre      press the highlighted key: a letter, SP, DEL, OK, RU/EN, ESC
 *
 * Returns 1 when the user confirms (text in `out`), 0 when cancelled.
 */
int keyboard_run(struct osd *d, int kfd, const char *title, const char *initial,
                 char *out, __SIZE_TYPE__ out_sz);

/* Рисует клавиатуру с заданным текстом (для снимка, без ввода). */
void draw_keyboard_preview(struct osd *d, const char *title, const char *text);

#endif
