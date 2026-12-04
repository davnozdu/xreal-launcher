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
    # IMU и магнитометр держим выключенными, пока AirMouse не нужен (экономия энергии)
    [ -x "$B/bin/sensors.sh" ] && "$B/bin/sensors.sh" off >/dev/null 2>&1
    echo "AirMouse: выключен"
    exit 0
fi

[ -x "$B/bin/xrealmouse" ] || { echo "AirMouse: нет $B/bin/xrealmouse"; exit 1; }
# USB HID (/dev/hidg1) обслуживается hid_report_service, а libimu.so без Pilot сам
# читает /dev/icm45600_* — поэтому AirMouse работает и с Pilot, и без него.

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

# Гироскоп и магнитометр включаем только на время режима: их 400-800 Гц прерывания
# стоят ~12 % ядра каждое, а в простое не нужны никому.
[ -x "$B/bin/sensors.sh" ] && "$B/bin/sensors.sh" on 400 >/dev/null 2>&1

"$B/bin/xrealmouse" >"$LOG" 2>&1 &
sleep 1
if ! kill -0 $! 2>/dev/null; then
    rm -f "$PIDF"
    [ -x "$B/bin/sensors.sh" ] && "$B/bin/sensors.sh" off >/dev/null 2>&1
    echo "AirMouse: не включился — $(tail -2 "$LOG" 2>/dev/null | tr '\n' ' ')"
    exit 1
fi
echo $! >"$PIDF"
echo "AirMouse: включён. Голова двигает курсор, центр = левый клик, ALT = правый; выход — дважды нажать центр+ALT вместе."
