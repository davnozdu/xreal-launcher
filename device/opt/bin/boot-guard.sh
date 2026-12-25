#!/bin/sh
# boot-guard.sh - count boots that never reached a healthy state, and drop into a safe
# boot when the count gets too high.
#
#   mark        called at the earliest userland point (S41): ++counter, and from 3 on
#               raise /usrdata/opt/var/RESCUE (survive removes it)
#   survive S   the boot is good: zero the counters; S=1 (EDID switch was skipped): do it now and
#               leave rescue mode by itself
#   ok          zero the counters: a reboot on purpose is not a crash (launcher, xreboot.sh)
#   status      print counter / rescue state
#
# Rescue keeps the glasses booting with the plain boot EDID and no rate switch, with
# telnetd up from the first second, so a broken DP path can never lock the device away.
V=/usrdata/opt/var
CNT=$V/boot-attempts
RESCUE=$V/RESCUE
RETRY=$V/RESCUE.retry     # DP switches tried after a rescue boot and not survived
CONF=/usrdata/xreal_launcher.conf
FPS=/usrdata/opt/bin/dp-fps.sh
EDID=/usrdata/opt/bin/dp-edid.sh
LOG=$V/log/boot-guard.log
up() { cut -d' ' -f1 /proc/uptime; }
clear_counts() { for f in "$CNT" "$V/dp-boot-count"; do echo 0 > "$f.new" && mv -f "$f.new" "$f"; done; }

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
survive)
    # Called by S47-dp once dpgdc has lived for 25 s. $2 = 1: this boot skipped the EDID switch.
    # Short boots are mostly a cable pulled early, not crashes. So a skipped switch is made up
    # for now, live, exactly like from the menu. Only if the glasses die in THAT switch, twice,
    # the rescue mode stays until someone removes it.
    [ -n "$(pidof dpgdc)" ] || { echo "$(up) no dpgdc, counters kept" >> "$LOG"; exit 0; }
    clear_counts; sync
    echo "$(up) healthy: counters cleared" >> "$LOG"
    [ "$2" = 1 ] || { rm -f "$RETRY"; exit 0; }
    n=$(cat "$RETRY" 2>/dev/null)
    case "$n" in ''|*[!0-9]*) n=0 ;; esac
    if [ "$n" -ge 2 ]; then
        : > "$RESCUE"; sync
        echo "$(up) the DP switch failed $n times: staying in rescue mode" >> "$LOG"
        exit 0
    fi
    # only over a live DP picture: a menu, an app or a test may hold DP off for a while
    while :; do
        [ -e /tmp/dp-edid.want ] && { rm -f "$RESCUE"; sync; echo "$(up) DP mode chosen by hand" >> "$LOG"; exit 0; }
        [ "$(cat /tmp/dp.mode 2>/dev/null)" = on ] && [ ! -e /tmp/dp-fps.hold ] &&
            [ "$("$FPS" 2>/dev/null || echo 0)" -gt 0 ] 2>/dev/null && break
        sleep 2
    done
    # the settings may have changed while waiting
    hz=$(sed -n 's/^dp_hz=\([0-9]*\).*/\1/p' "$CONF" 2>/dev/null | tail -1)
    case "${hz:-120}" in 120) id=4 ;; 90) id=3 ;; 60) id=1 ;; *) id=9 ;; esac
    [ "$(sed -n 's/^dp_3d=\([0-9]*\).*/\1/p' "$CONF" 2>/dev/null | tail -1)" = 3 ] && id=5
    echo $((n + 1)) > "$RETRY"; sync
    echo "$(up) false alarm: DP switch to $id now" >> "$LOG"
    [ "$id" = 9 ] || "$EDID" "$id" 9
    sleep 5
    [ -n "$(pidof dpgdc)" ] || exit 0
    rm -f "$RETRY" "$RESCUE"; sync
    echo "$(up) rescue mode off" >> "$LOG"
    ;;
ok)
    clear_counts; sync
    echo "$(up) counters cleared on purpose" >> "$LOG"
    ;;
status)
    echo "attempts=$(cat "$CNT" 2>/dev/null) rescue=$([ -e "$RESCUE" ] && echo on || echo off) uptime=$(up)"
    ;;
*)
    echo "usage: boot-guard.sh mark|survive 0/1|ok|status" >&2; exit 2 ;;
esac
