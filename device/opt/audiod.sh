#!/bin/sh
# audiod.sh — держит звук в очках включённым, когда хост не отдаёт DP-видео
# (очки работают как обычная USB-гарнитура). Штатно усилитель smartPA поднимает
# только удачный DP-линк, поэтому без этого демона поток с телефона доходит до
# очков, а динамики молчат.
#
# Что делает:
#  - при старте audio_service (и при первом запуске) включает усилитель;
#  - если UAC-захват залип в XRUN — перезапускает audio_service и включает снова;
#  - раз в минуту сверяет состояние усилителя и добивает, если он выключен.
#
# Логирует только изменения. Выключить: touch /usrdata/opt/audiod.off
B=/usrdata/opt
AUDQ=${AUDQ:-$B/bin/audq}
LOG=$B/var/log/audio-on.log
PCM=/proc/asound/card0/pcm0c/sub0/status
SV=/usr/usrdata/bin/runit/sv
mkdir -p "$B/var/log" 2>/dev/null

log() { echo "$(date '+%Y-%m-%d %H:%M:%S') $*" >> "$LOG"; }

PIDFILE=$B/audiod.pid
if [ -f "$PIDFILE" ]; then
    OLD=$(cat "$PIDFILE" 2>/dev/null)
    if [ -n "$OLD" ] && [ "$OLD" != "$$" ] && [ -d "/proc/$OLD" ]; then
        kill -9 "$OLD" 2>/dev/null
    fi
fi
echo $$ > "$PIDFILE"

state() { awk '/^state/{print $2}' "$PCM" 2>/dev/null; }

amp_on() {
    [ -x "$AUDQ" ] || { log "нет $AUDQ — усилитель включить нечем"; return 1; }
    LD_PRELOAD=/lib/libstdc++.so.6 LD_LIBRARY_PATH=/lib:/usr/lib "$AUDQ" paon >> "$LOG" 2>&1
}

restart_service() {
    log "XRUN: перезапуск audio_service"
    $SV restart /etc/services/audio_service >> "$LOG" 2>&1
    sleep 3
}

amp_disabled() {
    [ -x "$AUDQ" ] || return 1
    out=$(LD_PRELOAD=/lib/libstdc++.so.6 LD_LIBRARY_PATH=/lib:/usr/lib "$AUDQ" q 2>/dev/null)
    case "$out" in *"PAForceSound[L]: ret=0 val=1"*) return 1 ;; esac
    return 0
}

log "демон: старт, uptime=$(cut -d' ' -f1 /proc/uptime) boot=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"

lastpid=""
xrun=0
tick=0
while [ ! -e "$B/audiod.off" ]; do
    # pilot-off.sh unloaded Pilot for a 1080p phone stream: audq then hangs
    # forever (and would freeze this loop), so leave the amplifier alone until
    # the 6-click reboot brings Pilot back.
    if [ -e /tmp/pilot-off ]; then
        sleep 10
        continue
    fi
    pid=$(pidof audio_service 2>/dev/null)
    st=$(state)

    if [ -n "$pid" ] && [ "$pid" != "$lastpid" ]; then
        [ -n "$lastpid" ] && log "audio_service перезапущен ($lastpid -> $pid), включаю усилитель"
        sleep 2
        amp_on
        lastpid=$pid
        xrun=0
    elif [ "$st" = "XRUN" ]; then
        xrun=$((xrun + 1))
        if [ "$xrun" -ge 2 ]; then
            restart_service
            amp_on
            lastpid=$(pidof audio_service 2>/dev/null)
            xrun=0
        fi
    else
        xrun=0
    fi

    tick=$((tick + 1))
    if [ "$tick" -ge 6 ]; then
        tick=0
        if amp_disabled; then
            log "усилитель оказался выключен — включаю"
            amp_on
        fi
    fi

    sleep 10
done
log "демон: остановлен (audiod.off)"
rm -f "$PIDFILE"
