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

"$B/bin/xrealmouse" >"$LOG" 2>&1 &
echo $! >"$PIDF"
echo "AirMouse: включён. Голова двигает курсор, центр = левый клик, ALT = правый; выход — дважды нажать центр+ALT вместе."
