# Unified menu: plan

Spec: docs/superpowers/specs/2026-12-25-unified-menu-design.md

- [x] 1. `src/menu_ui.c/.h`: card, header, footer, row, message. Used by every screen. Card 1000 px wide.
- [x] 2. `menu_pages.h`: one section table for Settings and DP Menu, DP-only rows at the end of Screen;
      one `pager_run()` loop in `hw.c` for both; 3D Tuning drawn with the same rows.
- [x] 3. `main.c`: launcher list, status pages, messages for Enter to DP; 3D rows removed from the list.
- [x] 4. `portal.c`: same header / footer / colours, + = previous, - = next.
- [x] 5. EDID: one `edid_want()`; deferred while the link is down, sent after Enter to DP;
      `dp-edid.sh` waits for a running switch and applies the newest wish.
- [x] 6. English names (app.conf here, files.sh in xreal-portal).
- [x] 7. Tests: tests/menu_pages.c (every screen drawn, nothing cut), tests/menu_nav.c (hold X, sections),
      tests/dp_edid.sh (fast presses, fallback). ARM64 build.

Review focus: long app names; empty list; more than 10 apps; X held through a page change;
switch pressed again while the previous one runs; host without the chosen refresh rate.
