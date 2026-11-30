#!/bin/sh
# audio_on.sh — разовая активация звука в очках без DP-видео.
# 1) если UAC-захват залип в XRUN — перезапускаем audio_service;
# 2) включаем усилители smartPA L/R через IPC-сервис звука.
# Обычно не нужен: это делает демон audiod.sh (стартует из init.d/S60-audio-on).
B=/usrdata/opt
AUDQ=${AUDQ:-$B/bin/audq}
PCM=/proc/asound/card0/pcm0c/sub0/status

st=$(awk '/^state/{print $2}' $PCM 2>/dev/null)
echo "UAC state: ${st:-?}"
if [ "$st" = "XRUN" ]; then
    echo "перезапуск audio_service"
    /usr/usrdata/bin/runit/sv restart /etc/services/audio_service >/dev/null 2>&1
    sleep 3
    echo "UAC state now: $(awk '/^state/{print $2}' $PCM 2>/dev/null)"
fi
[ -x "$AUDQ" ] || { echo "нет $AUDQ"; exit 1; }
[ -e /tmp/pilot-off ] && { echo "Pilot выгружен для видео с телефона — после перезагрузки (6 кликов)"; exit 1; }
LD_PRELOAD=/lib/libstdc++.so.6 LD_LIBRARY_PATH=/lib:/usr/lib "$AUDQ" paon
