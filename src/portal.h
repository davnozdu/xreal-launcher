#ifndef XREAL_PORTAL_H
#define XREAL_PORTAL_H

#include "osd.h"

/* Builtin page: a grid of cards read from PORTAL_DIR/cards.tsv.
 *
 * Line format (tab separated, one card per line):
 *   title <TAB> subtitle <TAB> action <TAB> image-file
 * action is one of: video:<url|path>, url:<http...>, app:<command line>, none
 * image-file is relative to PORTAL_DIR (may be empty -> the card shows a
 * coloured placeholder with its initial).
 *
 * The page returns when the user closes it. If a card was chosen, `action` gets
 * the action string and the return value is 1; closing without a choice gives 0.
 */
int portal_screen(struct osd *d, int kfd, int menu_key, char *action, __SIZE_TYPE__ action_sz);

/* Рисует первую страницу портала один раз (для снимка). Возвращает число карточек. */
int portal_render(struct osd *d, int cursor);

#endif
