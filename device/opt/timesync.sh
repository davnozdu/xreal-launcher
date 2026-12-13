#!/bin/sh
# Keep the firmware clock synced independently of the USB network manager.
TIMESYNC=/usrdata/opt/bin/xreal_timesync
HTTPS_SYNC=/usrdata/xtorr/xtorr
SYNCED=/tmp/time.synced
NETWORK_EVENT=/tmp/xreal-time.network
LOG=/usrdata/opt/var/log/timesync.log

PIDFILE=/tmp/xreal-timesync.pid
if [ -r "$PIDFILE" ]; then
    read -r previous_pid < "$PIDFILE"
    if [ -n "$previous_pid" ] &&
            tr '\0' '\n' 2>/dev/null < "/proc/$previous_pid/cmdline" | grep -Fxq /usrdata/opt/timesync.sh; then
        exit 0
    fi
fi
echo $$ > "$PIDFILE"
trap 'rm -f "$PIDFILE"' EXIT
trap 'exit 0' HUP INT TERM

sync_clock() {
    if [ -x "$TIMESYNC" ] && result=$("$TIMESYNC" 2>&1); then
        printf '%s\n' "$result" | tail -1
        return 0
    fi
    if [ -x "$HTTPS_SYNC" ] && result=$("$HTTPS_SYNC" --time-sync 2>&1); then
        printf '%s\n' "$result" | tail -1
        return 0
    fi
    echo "No time source responded"
    return 1
}

previous_route=
previous_event=
next=0
while true; do
    route=$(awk '$2 == "00000000" { print $1, $3; exit }' /proc/net/route)
    event=$(cat "$NETWORK_EVENT" 2>/dev/null)
    read -r uptime_seconds _ < /proc/uptime
    now=${uptime_seconds%%.*}
    if [ "$route" != "$previous_route" ] || [ "$event" != "$previous_event" ]; then
        next=0
        previous_route=$route
        previous_event=$event
    fi
    if [ -n "$route" ] && [ "$now" -ge "$next" ]; then
        if result=$(sync_clock); then
            date +%s > "$SYNCED"
            next=$((now + 21600))
        else
            # Keep trying if tethering recovers without a USB or route event.
            next=$((now + 60))
        fi
        printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$result" >> "$LOG"
    fi
    if [ -f "$SYNCED" ] && [ "$now" -lt "$next" ]; then sleep 60; else sleep 5; fi
done
