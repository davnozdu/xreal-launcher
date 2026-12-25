# One look for all launcher menus

Approved by the user on 2026-12-25.

**Why:** the menu without DP (launcher, its pages) and the DP Menu look and behave differently;
the user wants one look that is pleasant and clear, the errors found and fixed, all names in English.

## Design
- One drawing module for every screen: launcher list, Settings, DP Menu, 3D Tuning, Web Server,
  Network. Style = the blue Settings card. Same card width, font sizes and hint wording everywhere.
- The Portal grid keeps its pictures and takes the same colours, header and footer.
- Settings and DP Menu share the sections Picture, Screen, 3D, Sound, System in this order.
  Mini Screen and Wide Screen exist only in the DP Menu.
- 3D Mode / Depth 3D / Depth Algo leave the launcher list and live in Settings -> 3D.
- One name per setting. Every visible string is English.
- Hold X: one step back inside pages; reboot only in the launcher list.

## Errors to fix
1. Fast switching of DP modes loses the second press (dp-edid.sh exits when busy).
2. DP Refresh from Settings runs while the DP link is down and falls back to AUTO.
3. DP Refresh leaves FULL-SBS shown as on although its EDID is gone.
4. Enter to DP without a signal gives no message for up to 8 s.
5. Web Server / Network keep the panel on after the glasses are taken off.
6. + and - are reversed in the Portal grid.
7. Hold X means different things on different pages.

## Approaches
- Shared module (chosen): the screens cannot drift apart again.
- Recolour the old screens: cheaper, but five copies of the same drawing stay.

## Limits
- Pictures of all screens go to the user first; installing on the glasses needs a separate yes.
- Not touched: uncommitted work of other sessions, setting keys in xreal_launcher.conf.
