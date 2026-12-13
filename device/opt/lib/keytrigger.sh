#!/bin/sh
# keytrigger.sh - temple button gesture daemon.
#
# Measured on One Pro: one gpio-keys device /dev/input/event0, main button code
# 373 (0x175), EV_KEY value 1=press 0=release, click ~0.12-0.16 s. A 4-click
# series shows 0.24-0.32 s gaps, a pause between series 2.6-4.0 s. Pilot does
# NOT EVIOCGRAB the device, so this runs alongside it untouched.
#
# Gestures (a series is dispatched only after SETTLE seconds without a new
# click, so 6 clicks never fires the 4-click action on its way):
#   4 clicks  -> /usrdata/opt/trigger.action   (menu / launcher)
#   6+ clicks -> sync + busybox reboot -f      (recovery when Pilot came up bad)
#
# Idle cost: one blocking read() on the device, no polling.

DEV=${DEV:-/dev/input/event0}
LOG=${LOG:-/usrdata/opt/var/log/trigger.log}
CLICKS_MENU=${CLICKS_MENU:-4}
CLICKS_REBOOT=${CLICKS_REBOOT:-6}
CLICK_GAP=${CLICK_GAP:-0.6}
SETTLE=${SETTLE:-0.8}
KEY_CODE="01 00 75 01"           # EV_KEY / code 373, little-endian

STATE=/tmp/keytrigger.count       # tmpfs: per-boot, fine to lose
SERIAL=/tmp/keytrigger.serial
LAST=/tmp/keytrigger.last

log() {
    echo "$(cut -d' ' -f1 /proc/uptime) keytrigger: $*" >> "$LOG"
    sync   # clicks are rare; without this an abrupt reboot leaves a zero-filled tail
}

dispatch() {
    n=$1
    if [ "$n" -ge "$CLICKS_REBOOT" ]; then
        log "REBOOT requested ($n clicks)"
        sync
        busybox reboot -f
    elif [ "$n" -eq "$CLICKS_MENU" ]; then
        log "MENU requested ($n clicks)"
        if [ -x /usrdata/opt/trigger.action ]; then
            setsid /usrdata/opt/trigger.action >> "$LOG" 2>&1 < /dev/null &
        else
            log "no /usrdata/opt/trigger.action"
        fi
    else
        log "series of $n ignored"
    fi
}

echo 0 > "$STATE"; echo 0 > "$SERIAL"; echo 0 > "$LAST"
log "start (dev=$DEV menu=$CLICKS_MENU reboot=$CLICKS_REBOOT gap=$CLICK_GAP settle=$SETTLE pid=$$)"

while :; do
    ev=$(dd if="$DEV" bs=24 count=1 2>/dev/null | tail -c 8 | od -An -v -tx1 | tr -s ' ')
    ev=${ev# }; ev=${ev% }
    [ -z "$ev" ] && { log "short read, reopening"; sleep 1; continue; }

    case "$ev" in
        "$KEY_CODE 01 00 00 00")          # press
            now=$(cut -d' ' -f1 /proc/uptime)
            prev=$(cat "$LAST" 2>/dev/null || echo 0)
            echo "$now" > "$LAST"
            count=$(cat "$STATE" 2>/dev/null || echo 0)
            same=$(awk -v a="$now" -v b="$prev" -v g="$CLICK_GAP" 'BEGIN { print ((a-b) <= g) ? 1 : 0 }')
            if [ "$same" = "1" ]; then count=$((count + 1)); else count=1; fi
            echo "$count" > "$STATE"

            # arm the settle timer; any later click invalidates it via SERIAL
            serial=$(($(cat "$SERIAL" 2>/dev/null || echo 0) + 1))
            echo "$serial" > "$SERIAL"
            ( sleep "$SETTLE"
              [ "$(cat "$SERIAL" 2>/dev/null)" = "$serial" ] || exit 0
              dispatch "$(cat "$STATE" 2>/dev/null || echo 0)"
              echo 0 > "$STATE" ) &
            ;;
        *) : ;;   # release, EV_SYN, other keys - ignore
    esac
done
