#!/bin/sh
# pilot-off.sh - completely unload Pilot via runit and free VB pool 6 for a 1080p stream.
# Runs in the player child before the decoder starts (so it never blocks the launcher).
# Unloading Pilot frees ~60 MB Linux RAM, releases /dev/icm45600_* (live IMU without EBUSY),
# and stops Pilot from competing for /dev/ec and /dev/input/event0.
SV_CTL=/etc/services/pilot/supervise/control
if [ -p "$SV_CTL" ] && pidof pilot >/dev/null 2>&1; then
    printf 'dk' > "$SV_CTL" 2>/dev/null || true
    echo "pilot-off: unloaded Pilot via runit"
fi

MARK=/tmp/pilot-off
[ -e "$MARK" ] && exit 0
# With a DP picture coming in (a laptop on the cable) media_service uses pool 6: released,
# it spins on the freed blocks (115% CPU) and floods the kernel log. Keep it then.
fps=$(cat /sys/devices/platform/soc/a0a0000.dp/dprx_video_attrs/fps 2>/dev/null)
if [ "${fps:-0}" -gt 0 ] 2>/dev/null; then
    echo "pilot-off: DP input active ($fps fps), pool 6 kept"
    exit 0
fi
touch "$MARK"
LD_LIBRARY_PATH=/lib:/usr/lib:/usrdata/pilot/bin /usrdata/opt/bin/vbtool down 6
grep remain /proc/media-mem 2>/dev/null | sed 's/^ */pilot-off: MMZ /'
exit 0
