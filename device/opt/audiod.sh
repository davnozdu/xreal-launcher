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
    # the pidfile survives reboots: only kill OLD if it really is audiod.sh (a reused pid
    # can be the launcher or any other service started earlier in this boot)
    if [ -n "$OLD" ] && [ "$OLD" != "$$" ] && [ -r "/proc/$OLD/cmdline" ] && tr "\\0" "\\n" < "/proc/$OLD/cmdline" 2>/dev/null | grep -q audiod.sh; then
        kill -9 "$OLD" 2>/dev/null
    fi
fi
echo $$ > "$PIDFILE"

state() { awk '/^state/{print $2}' "$PCM" 2>/dev/null; }

# audq does its work and prints the result, but does not exit afterwards (its IPC
# client keeps it alive). Waiting for it froze this daemon after the first call,
# so every call runs in the background and is killed after 4 s.
run_audq() {
    out=/tmp/audq.$$
    LD_PRELOAD=/lib/libstdc++.so.6 LD_LIBRARY_PATH=/lib:/usr/lib "$AUDQ" "$@" > "$out" 2>&1 &
    qpid=$!
    n=0
    while [ $n -lt 8 ] && kill -0 "$qpid" 2>/dev/null; do sleep 0.5; n=$((n + 1)); done
    kill -9 "$qpid" 2>/dev/null
    wait "$qpid" 2>/dev/null
    cat "$out"
    rm -f "$out"
}

amp_on() {
    [ -x "$AUDQ" ] || { log "нет $AUDQ — усилитель включить нечем"; return 1; }
    run_audq paon >> "$LOG" 2>&1
}

restart_service() {
    log "XRUN: перезапуск audio_service"
    $SV restart /etc/services/audio_service >> "$LOG" 2>&1
    sleep 3
}

amp_disabled() {
    [ -x "$AUDQ" ] || return 1
    out=$(run_audq q 2>/dev/null)
    case "$out" in *"PAForceSound[L]: ret=0 val=1"*) return 1 ;; esac
    return 0
}

log "демон: старт, uptime=$(cut -d' ' -f1 /proc/uptime) boot=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"

lastpid=""
xrun=0
tick=0
while [ ! -e "$B/audiod.off" ]; do
    pid=$(pidof audio_service 2>/dev/null)
    st=$(state)

    if [ -n "$pid" ] && [ "$pid" != "$lastpid" ]; then
        [ -n "$lastpid" ] && log "audio_service перезапущен ($lastpid -> $pid), включаю усилитель"
        sleep 2
        amp_on
        # its continuous stream died with it: start xreal_audiod over
        [ -n "$lastpid" ] && kill $(pidof xreal_audiod) 2>/dev/null
        lastpid=$pid
        xrun=0
    elif [ -e /tmp/xreal-audio-stuck ]; then
        # xreal_audiod saw audio_service stop reading every new stream: only a restart helps
        rm -f /tmp/xreal-audio-stuck
        log "audio_service не читает поток — перезапускаю"
        kill $(pidof xreal_audiod) 2>/dev/null
        restart_service
        amp_on
        lastpid=$(pidof audio_service 2>/dev/null)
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

    # firmware 15.1.03.603 raised the speaker voltage limit (right speaker rasps on loud peaks):
    # keep the settings of 15.1.03.522. Off: touch $B/var/amp-tune.off and replug
    if [ -n "$pid" ] && [ -x "$B/bin/amp-tune" ] && [ ! -e "$B/var/amp-tune.off" ]; then
        "$B/bin/amp-tune" keep >> "$LOG" 2>&1
    fi

    # continuous audio stream for the players (needs the shim in audio_service, see
    # /etc/services/audio_service/run); restarted if it ever exits
    if [ -x "$B/bin/xreal_audiod" ] && [ -n "$pid" ] && ! pidof xreal_audiod > /dev/null 2>&1 &&
       grep -q xreal_audio_shim /proc/$pid/maps 2>/dev/null; then
        LD_LIBRARY_PATH=/lib:/usr/lib:/usrdata/pilot/bin "$B/bin/xreal_audiod" >> "$( [ -e "$B/audiod.log.on" ] && echo "$B/var/log/xreal-audiod.log" || echo /dev/null )" 2>&1 &
        log "xreal_audiod запущен"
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
