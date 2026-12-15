#!/bin/sh
# boot-guard.sh - count boots that never reached a healthy state, and drop into a safe
# boot when the count gets too high.
#
#   mark        called at the earliest userland point (S41): ++counter, and from 3 on
#               raise /usrdata/opt/var/RESCUE (sticky until someone removes it)
#   wait N      background: after N seconds, if this boot is still healthy, zero the counter
#   ok          zero the counter by hand
#   status      print counter / rescue state
#
# Rescue keeps the glasses booting with the plain boot EDID and no rate switch, with
# telnetd up from the first second, so a broken DP path can never lock the device away.
V=/usrdata/opt/var
CNT=$V/boot-attempts
RESCUE=$V/RESCUE
LOG=$V/log/boot-guard.log
up() { cut -d' ' -f1 /proc/uptime; }

case "$1" in
mark)
    n=$(cat "$CNT" 2>/dev/null)
    case "$n" in ''|*[!0-9]*) n=0 ;; esac
    n=$((n + 1))
    if echo "$n" > "$CNT.new" 2>/dev/null; then mv -f "$CNT.new" "$CNT"; sync; fi
    if [ "$n" -ge 3 ] && [ ! -e "$RESCUE" ]; then
        echo "$(up) attempt $n: rescue mode ON" >> "$LOG"
        : > "$RESCUE"; sync
    fi
    echo "$(up) attempt $n" >> "$LOG"
    echo "$n"
    ;;
wait)
    secs=${2:-60}; sleep "$secs"
    if [ -n "$(pidof dpgdc)" ] || [ -n "$(pidof pilot)" ]; then
        if [ "$(up)" -ge "$secs" ]; then
            echo 0 > "$CNT.new" && mv -f "$CNT.new" "$CNT" && sync
            echo "$(up) healthy after ${secs}s, counter cleared" >> "$LOG"
        fi
    else
        echo "$(up) no dpgdc/pilot after ${secs}s, counter kept" >> "$LOG"
    fi
    ;;
ok)
    echo 0 > "$CNT.new" && mv -f "$CNT.new" "$CNT" && sync
    echo "$(up) counter cleared by hand" >> "$LOG"
    ;;
status)
    echo "attempts=$(cat "$CNT" 2>/dev/null) rescue=$([ -e "$RESCUE" ] && echo on || echo off) uptime=$(up)"
    ;;
*)
    echo "usage: boot-guard.sh mark|wait <s>|ok|status" >&2; exit 2 ;;
esac
