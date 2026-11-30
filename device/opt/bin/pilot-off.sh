#!/bin/sh
# pilot-off.sh - free MMZ for a 1080p phone stream (MMZ ~40 MB free -> ~65 MB, and the
# player borrows its display buffers from the idle DP-input pool 4: XREAL_DISPLAY_POOL).
# The launcher runs it in the player's child before the decoder starts.
#
# Pilot is KEPT running. Unloading it was tried and dropped: the launcher stopped
# answering the phone for >6 s (the phone gave up on the first attempt), the
# glasses hung, and the lenses were no longer darkened. Only VB pool 6 is released:
# pool 2 (DP input frames) makes media_service spin on the freed blocks (~24% CPU)
# and the small 4 KB pools carry the audio. Measured with pool 6 + borrowed
# display buffers: 1080p in hardware, 0 dropped, no extra CPU load.
#
# The normal DP picture comes back after a reboot: 6 clicks on the temple button.
# The file keeps its old name because the launcher binary calls this path.
MARK=/tmp/pilot-off
[ -e "$MARK" ] && exit 0
touch "$MARK"
LD_LIBRARY_PATH=/lib:/usr/lib:/usrdata/pilot/bin /usrdata/opt/bin/vbtool down 6
grep remain /proc/media-mem 2>/dev/null | sed 's/^ */pilot-off: MMZ /'
exit 0
