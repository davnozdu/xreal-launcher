#!/bin/sh
# dp-edid.sh <id> [fallback_id] - switch the DP EDID the glasses offer the host, safely.
#  4 = 1920x1080 @ 120 Hz only (macOS then runs the glasses at 120 Hz), 5 = 3840x1080 @ 60 Hz
#  (Full-SBS 3D), 9 = boot default (90/60/120 multirefresh; macOS picks 60). See dp/edidtool.c.
# A switch drops HPD and the DP video clock for 1-4 s. Reading the RX video registers
# (dprx_video_attrs: fps, hres, ...) without that clock hangs the SoC, and cpufreqd reads fps
# every few seconds: fps is masked with 0 until the clock is back. The clock is watched via
# the clk framework (debugfs), never via RX registers. If the host does not bring the link
# up within 10 s (a host without 120 Hz), the fallback id (9) is restored.
ID=$1; FB=${2:-9}
[ -n "$ID" ] || { echo "usage: dp-edid.sh <id> [fallback]" >&2; exit 2; }
V=/sys/devices/platform/soc/a0a0000.dp/dprx_video_attrs
CK=/sys/kernel/debug/clk/cgu_dp_vid_clk/clk_enable_count
T=/usrdata/opt/var/edidtool
LOG=/usrdata/opt/var/log/dp-edid.log
export LD_LIBRARY_PATH=/lib:/usr/lib
log() { echo "$(cut -d' ' -f1 /proc/uptime) $*" >> "$LOG"; }
[ -x "$T" ] && [ -r "$CK" ] || { log "no edidtool or clk debugfs"; exit 1; }
# Several presses in a row: wait for the running switch, then go straight to the newest wish.
# Skipping a press here left the menu and the real mode different.
WANT=/tmp/dp-edid.want
echo "$ID" > $WANT
exec 9>/tmp/dp-edid.lock
flock 9 || { log "no lock"; exit 1; }
ID=$(cat $WANT 2>/dev/null); ID=${ID:-$1}
cur=$("$T" get 2>/dev/null | tail -1)
[ "$cur" = "$ID" ] && { log "edid already $ID"; exit 0; }
touch /tmp/dp-edid.busy
trap 'rm -f /tmp/dp-edid.busy' EXIT
wait_clk() { n=0; while [ $n -lt $(($1 * 4)) ]; do [ "$(cat $CK 2>/dev/null)" -gt 0 ] 2>/dev/null && return 0; usleep 250000; n=$((n + 1)); done; return 1; }

ino=$(ls -i /tmp/dp.mode 2>/dev/null)
mode=$(cat /tmp/dp.mode 2>/dev/null)
pidof dpgdc >/dev/null 2>&1 && { echo off > /tmp/dp.mode; usleep 600000; }
# xreal_fpsguard (S42) keeps the attribute masked for the whole boot: ask it for 0 with a
# hold instead of stacking our own bind mount. Without the guard, mask it ourselves.
guard=0
mounted=0
if pidof xreal_fpsguard >/dev/null 2>&1; then
    guard=1
    : > /tmp/dp-fps.hold
else
    echo 0 > /tmp/xr-dp-fps.0
    mountpoint -q $V/fps || { mount --bind /tmp/xr-dp-fps.0 $V/fps && mounted=1; }
fi
log "edid $cur -> $ID"
rm -f /tmp/dp-edid.fallback
"$T" set "$ID" >> "$LOG" 2>&1
usleep 1500000            # HPD/clock go down right after the set; do not catch the old clock
if wait_clk 10; then
    log "link up with $ID"; rc=0
else
    log "no link with $ID in 10 s -> $FB"
    [ "$(cat $WANT 2>/dev/null)" = "$ID" ] && echo "$FB" > $WANT   # those waiting must not retry it
    rm -f /tmp/dp_wide      # the wide screen went with that EDID
    "$T" set "$FB" >> "$LOG" 2>&1
    usleep 1500000
    echo "$FB" > /tmp/dp-edid.fallback   # the menu shows that the chosen mode is not the real one
    if wait_clk 15; then rc=1; else log "no link with $FB either: fps stays masked"; mounted=0; rc=2; fi
fi
usleep 800000
[ "$guard" = 1 ] && rm -f /tmp/dp-fps.hold
[ "$mounted" = 1 ] && umount $V/fps
# The launcher replaces the file (new inode) when the user leaves or enters DP meanwhile: its word wins.
[ -n "$mode" ] && [ "$(ls -i /tmp/dp.mode 2>/dev/null)" = "$ino" ] && echo "$mode" > /tmp/dp.mode
# Keep "switch running" until the guard has published the new link's fps: between the
# hold going away and the guard's next 300 ms tick fps still reads 0, and the launcher's
# boot wait took that gap for "no host" and opened the menu (HPD down).
if [ "$rc" != 2 ]; then
    n=0
    while [ $n -lt 15 ]; do
        f=$(/usrdata/opt/bin/dp-fps.sh 2>/dev/null)
        [ "${f:-0}" -gt 0 ] 2>/dev/null && break
        usleep 100000; n=$((n + 1))
    done
fi
rm -f /tmp/dp-edid.busy
log "done rc=$rc"
exit $rc
