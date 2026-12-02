#!/bin/sh
# AirMouse: гироскоп очков работает как мышь для подключённого хоста.
# Повторный запуск из меню выключает режим.
B=/usrdata/opt
PIDF=$B/var/xrealmouse.pid
LOG=$B/var/log/xrealmouse.log

running() {
    [ -f "$PIDF" ] || return 1
    pid=$(cat "$PIDF" 2>/dev/null)
    [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null
}

if running; then
    kill "$(cat "$PIDF")" 2>/dev/null
    rm -f "$PIDF"
    echo "AirMouse: выключен"
    exit 0
fi

[ -x "$B/bin/xrealmouse" ] || { echo "AirMouse: нет $B/bin/xrealmouse"; exit 1; }
# USB HID хоста держит Pilot: он должен работать. /tmp/pilot-off значит только, что
# освобождён видеопул (pilot-off.sh), сам Pilot при этом жив — это не помеха.
if ! pidof pilot >/dev/null 2>&1; then
    echo "AirMouse: Pilot не запущен — перезагрузи очки (6 кликов)"
    exit 1
fi

# Меню лаунчера держит event0 эксклюзивно — тогда режим не включаем,
# иначе оба процесса застревают и кнопки пропадают у Pilot.
if [ -f "$B/var/menu.open" ]; then
    lpid=$(cat "$B/var/menu.open" 2>/dev/null)
    if [ -n "$lpid" ] && kill -0 "$lpid" 2>/dev/null; then
        echo "AirMouse: открыто меню лаунчера — закрой его и повтори"
        exit 1
    fi
    rm -f "$B/var/menu.open"
fi

"$B/bin/xrealmouse" >"$LOG" 2>&1 &
sleep 1
if ! kill -0 $! 2>/dev/null; then
    rm -f "$PIDF"
    echo "AirMouse: не включился — $(tail -2 "$LOG" 2>/dev/null | tr '\n' ' ')"
    exit 1
fi
echo $! >"$PIDF"
echo "AirMouse: включён. Голова двигает курсор, центр = левый клик, ALT = правый; выход — дважды нажать центр+ALT вместе."
