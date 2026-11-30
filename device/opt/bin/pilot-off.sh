#!/bin/sh
# pilot-off.sh - unload Pilot and release its large MMZ pools before a phone stream,
# so the hardware H.264 decoder has room for 1080p (MMZ ~40 MB free -> ~130 MB,
# RAM ~23 MB free -> ~110 MB: Pilot alone holds 146 MB).
#
# The speakers keep working without Pilot (audio_service plays the USB stream and
# audiod.sh holds the amplifier on). Only the small 4 KB pools must stay: releasing
# them silenced the audio, which is why vbtool frees frame-sized pools only.
#
# Pilot is not needed while xreal_miniplay owns the OLED. It cannot be started
# again in place (a second instance hangs in the coprocessor RPC), so it comes
# back with a reboot: 6 clicks on the temple button.
#
# Order matters: an immediate SIGKILL can leave Pilot as a zombie stuck in an
# RPC call, holding its 14 MB. TERM first, then KILL.
MARK=/tmp/pilot-off
[ -e "$MARK" ] && exit 0
R=/usr/usrdata/bin/runit
pid=$(pidof pilot)
if [ -n "$pid" ]; then
    echo "pilot-off: stopping pilot $pid"
    $R/sv down /etc/services/pilot 2>/dev/null || kill -TERM "$pid"
    n=0
    while [ $n -lt 3 ] && kill -0 "$pid" 2>/dev/null; do sleep 1; n=$((n + 1)); done
    kill -9 "$pid" 2>/dev/null
    n=0
    while [ $n -lt 5 ] && [ -d "/proc/$pid" ]; do sleep 1; n=$((n + 1)); done
fi
touch "$MARK"
LD_LIBRARY_PATH=/lib:/usr/lib:/usrdata/pilot/bin /usrdata/opt/bin/vbtool down
grep remain /proc/media-mem 2>/dev/null | sed 's/^ */pilot-off: MMZ /'
exit 0
