"""Extracts the drawing and menu code for tests/menu_pages.c (run from the repository root):
  python3 tests/menu_pages.py /tmp/m && cc -Isrc -I/tmp/m tests/menu_pages.c -o /tmp/menu && /tmp/menu"""
import re,sys
out=sys.argv[1]
s=open('src/osd.c').read()
a=s.index('void osd_clear_alpha(')
k=s.index('static inline uint32_t *pixels_of(')
help=s[k:s.index('int osd_use_compositor')]
open(out+'/osd_draw.inc','w').write('#include <stdint.h>\n#include <string.h>\n#include <stdio.h>\n#include "osd.h"\n'+'\n'.join(l for l in s[:a].splitlines() if 'font8x8' in l and '#include' in l)+'\n'+help+s[a:])
h=open('src/hw.c').read()
i=h.index('static const char *item_label(int id) {'); j=h.index('static int item_value(int id, char *o')
open(out+'/menu_items.inc','w').write(h[i:j]+'''static int item_value(int id, char *o, size_t n) {
 static const char *const t[31]={"100%","100%","100%","OFF","OFF","ANCHOR","3.0 s","10.0 m","READING","OFF","OFF","NEUTRAL","OFF","OFF","VOLUME","FULL SBS","-100 px","120 Hz","VIRTUAL 7.1","2D TO 3D","STANDARD",">","STRONG","55 / 58 C","OFF","OFF","STRONG","RIGHT","TALL","AUTO","SOFT"};
 snprintf(o,n,"%s",t[id]); return id==0||id==1||id==2||id==6||id==7||id==16?100:-1; }
''')
