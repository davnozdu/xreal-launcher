#!/bin/sh
# pilot-off.sh - free MMZ for a 1080p phone stream (MMZ ~40 MB free -> ~115 MB).
# The launcher runs it in the player's child before the decoder starts.
#
# Pilot is KEPT running. Unloading it was tried and dropped: the launcher stopped
# answering the phone for >6 s (the phone gave up on the first attempt), the
# glasses hung, and the lenses were no longer darkened. What frees the memory is
# releasing the large VB pools that mpp_vb_config created for the DP input;
# vbtool leaves the small 4 KB pools alone because they carry the audio.
#
# The DP input loses its buffers, so the normal DP picture comes back only after
# a reboot: 6 clicks on the temple button. The file keeps its old name because
# the launcher binary calls this path.
MARK=/tmp/pilot-off
[ -e "$MARK" ] && exit 0
touch "$MARK"
LD_LIBRARY_PATH=/lib:/usr/lib:/usrdata/pilot/bin /usrdata/opt/bin/vbtool down
grep remain /proc/media-mem 2>/dev/null | sed 's/^ */pilot-off: MMZ /'
exit 0
