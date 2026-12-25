"""Pulls the drawing and menu code out of src/ for the menu tests and runs them (from the repo root):
  python3 tests/menu_pages.py OUTDIR      -> OUTDIR/*.ppm, one picture per screen"""
import os, subprocess, sys
out = sys.argv[1]
rd = lambda f: open(f).read()
def cut(s, a, b): i = s.index(a); return s[i:s.index(b, i)]
def put(n, s): open(os.path.join(out, n), 'w').write(s)
os.makedirs(out + '/linux', exist_ok=True)
put('linux/input.h', '''#ifndef T_INPUT
#define T_INPUT
#include <sys/time.h>
struct input_event { struct timeval time; unsigned short type, code; int value; };
#define EV_KEY 1
#endif
''')
s = rd('src/osd.c'); a = s.index('void osd_clear_alpha(')
put('osd_draw.c', '#include <stdint.h>\n#include <string.h>\n#include <stdio.h>\n#include "osd.h"\n'
    + '\n'.join(l for l in s[:a].splitlines() if 'font8x8' in l and '#include' in l) + '\n'
    + cut(s, 'static inline uint32_t *pixels_of(', 'int osd_use_compositor') + s[a:])
h = rd('src/hw.c')
put('items.inc', cut(h, 'static const char *item_label(int id) {', 'static int item_value(int id, char *o'))
put('nav.inc', cut(h, '/* + / - */\nstatic void pager_key', 'static void adjust_row(int row, int delta) {')
    + cut(h, 'static int pager_run(', 'void settings_screen(struct osd *d'))
put('tune.inc', cut(h, '            struct ui_card c = ui_card(d, ROWS', '            if (osd_present(d)) return;'))
put('list.inc', cut(rd('src/main.c'), 'static const char *kind_name(', '/* -------------------------------------------------------------- launching'))
cc = ['cc', '-g', '-fsanitize=address,undefined', '-Isrc', '-Idp', '-I' + out, '-Wall', '-Wno-unused']
for t, extra in (('menu_pages', ['src/portal.c', '-Wno-everything']), ('menu_nav', [])):
    exe = os.path.join(out, t)
    subprocess.run(cc + ['tests/%s.c' % t, 'src/menu_ui.c', out + '/osd_draw.c'] + extra + ['-lm', '-o', exe], check=True)
    subprocess.run([exe, out], check=True)
