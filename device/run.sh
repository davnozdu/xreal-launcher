#!/bin/sh
# /usrdata/run.sh - user boot hook.
#
# Chain (verified on the glasses):
#   /etc/inittab -> /etc/init.d/rcS -> mppsvc_initpre.sh -> sv up /etc/services/initcore
#   /etc/services/initcore/run  ->  . /usr/usrdata/run.sh &   (root, before pilot starts)
#   /usr/usrdata/run.sh (vendor, rootfs) -> 4-line stub appended by us -> this file
#
# Two quirks of this build that shape the code below:
#  1. /usr/usrdata is a REAL DIRECTORY in rootfs, not the symlink rcS tries to make
#     (the `if [ ! -d ]` guard is always false). So the vendor hook lives in rootfs;
#     our real scripts stay on /usrdata (487 MB free) and only a stub is in rootfs.
#  2. A boot_id guard keys the body to the current boot: /tmp is not usable yet at
#     this point (its tmpfs is mounted later and hides an earlier lock), and a stale
#     pidfile could otherwise silence the hook after a crash. Measured: one call per
#     boot on this build; the guard is defensive, not a workaround for a known double
#     call.

OPT=/usrdata/opt
LOG=/tmp/boot.log          # RAM only: the hook runs once per boot, /tmp is wiped with power
mkdir -p "$OPT/var/log" 2>/dev/null

BOOT_ID=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)
DONE=$OPT/var/hook.done

if [ "$BOOT_ID" = "$(cat $DONE 2>/dev/null)" ]; then
    echo "--- duplicate hook call pid=$$ boot_id=$BOOT_ID -> skipped" >> "$LOG"
    exit 0
fi
echo "$BOOT_ID" > "$DONE"

[ -x $OPT/bin/sensors.sh ] && $OPT/bin/sensors.sh off
# Boot state: sensors off so Pilot meets a clean IMU FIFO; Pilot enables them itself at start.
# Mode switching is sensors-follow.sh.
[ -x $OPT/bin/sensors-follow.sh ] && ( setsid $OPT/bin/sensors-follow.sh >>/tmp/sensors-follow.log 2>&1 & )
if [ -x "$OPT/rc.unslung" ]; then
    "$OPT/rc.unslung" >> "$LOG" 2>&1
fi

# Boot counter & diagnostics in the background so sync/df/ps never block launcher/dpgdc startup.
# Lens EC dimming is handled synchronously (<1 ms for both eyes) by xreal_launcher via /dev/ec.
(
    BOOTS=$(cat "$OPT/var/boot-count" 2>/dev/null)
    BOOTS=$((${BOOTS:-0} + 1))
    echo "$BOOTS" > "$OPT/var/boot-count"; sync
    {
        echo "--- boot #$BOOTS  uptime=$(cut -d' ' -f1 /proc/uptime)  pid=$$  ppid=$PPID  uid=$(id -u)"
        echo "    pilot=$(pidof pilot || echo not-running)  media=$(ps w | grep -c "[m]edia_service")  usrdata_free=$(df -m /usrdata | tail -1 | awk '{print $4}')MB  boot_id=$BOOT_ID"
    } >> "$LOG" 2>&1
) &

# Watchdog for the auto-menu mode: the launcher uses Pilot only to bring the video
# path up, then releases it. If the launcher never appears, hand the display back
# to Pilot so the glasses do not end up dark and deaf.
(
    sleep 25
    if ! pidof xreal_launcher >/dev/null 2>&1; then
        echo "    watchdog: launcher missing, pilot resumed" >> "$LOG" 2>&1
        rm -f /etc/services/pilot/down
        /usr/usrdata/bin/runit/sv up /etc/services/pilot >/dev/null 2>&1
    fi
) &

echo "    hook done (fast boot, EC via launcher, watchdog armed)" >> "$LOG" 2>&1
