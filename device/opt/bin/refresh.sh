#!/bin/sh
# refresh.sh — переключение частоты обновления (пункт меню лаунчера).
#
# Цикл: 120 -> 90 -> 60 -> 120 Гц. Выбор пишется в /usrdata/opt/var/refresh.conf,
# оттуда его забирает демон на маке (xreal-refresh.sh) и применяет через
# displayplacer. Если хост не умеет выбранную частоту — демон на маке сам
# спускается ниже (120 -> 90 -> 60), поэтому здесь проверять нечего.

CONF=/usrdata/opt/var/refresh.conf
APP=/usrdata/opt/packages/refresh/app.conf
SCAN=/usrdata/opt/lib/scan_apps.sh

cur=120
[ -f "$CONF" ] && cur=$(sed -n 's/^RATE=\([0-9][0-9]*\).*/\1/p' "$CONF" | tail -1)
[ -n "$cur" ] || cur=120

case "$cur" in
    120) next=90  ;;
    90)  next=60  ;;
    *)   next=120 ;;
esac

printf 'RATE=%s\n' "$next" > "$CONF"

# подпись пункта меню показывает текущее значение
if [ -f "$APP" ]; then
    sed -i "s/^name=.*/name=Refresh Rate: ${next} Hz/" "$APP" 2>/dev/null
fi
[ -x "$SCAN" ] && "$SCAN" >/dev/null 2>&1

echo "refresh: ${cur} -> ${next} Hz"
