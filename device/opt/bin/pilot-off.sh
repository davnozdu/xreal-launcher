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
fps=$(/usrdata/opt/bin/dp-fps.sh 2>/dev/null)   # clock-guarded: a raw read hangs the SoC
case "$fps" in
    0) ;;
    *) echo "pilot-off: DP state ($fps), pool 6 kept"; exit 0 ;;
esac
released=$(LD_LIBRARY_PATH=/lib:/usr/lib:/usrdata/pilot/bin /usrdata/opt/bin/vbtool down 6) || exit 1
printf '%s\n' "$released"
case "$released" in
    *"pool 6 ("*" released"*) touch "$MARK" || exit 1 ;;
    *) exit 1 ;;
esac
grep remain /proc/media-mem 2>/dev/null | sed 's/^ */pilot-off: MMZ /'
exit 0
