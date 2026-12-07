#!/bin/sh
# sensors-follow.sh — IMU/magnetometer follow the current mode.
#
#   AirMouse running        -> hands off (airmouse.sh drives the sensors itself)
#   phost running           -> hands off (Pilot-free DP host: the stock 3DoF owns libimu;
#                              dpgdc stops phost when Head Follow is off)
#   launcher menu open      -> off   (pilot is stopped, nothing reads them)
#   pilot stopped (SIGSTOP) -> off
#   pilot running           -> on    (repair: the IMU must feed 3DoF tracking)
#   no pilot at all         -> leave alone (boot, or the launcher owns the display)
#
# Started from /usrdata/run.sh, one tick every 2 s. Rules learned the hard way:
#  * never touch the sensors during the first BOOT_GRACE seconds — run.sh sets the
#    boot state and pilot configures the same IMU FIFO a few seconds later; writing
#    under it produces a storm of `inv_mpu: imu fifo count mismatch` and a wedged IMU;
#  * never turn them off just because pilot is absent — that is the normal state for
#    the first ~20 s of every boot and again while the launcher holds the display;
#  * read the state back from the kernel instead of remembering it, and write only on
#    a mismatch: repeating `off` is what trips the driver bug (WARNING __free_irq).
B=/usrdata/opt/bin
PIDF=/usrdata/opt/var/xrealmouse.pid
DRY=${DRY:-0}
SLEEP=${SLEEP:-2}
BOOT_GRACE=${BOOT_GRACE:-60}

airmouse_running() {
    [ -f "$PIDF" ] || return 1
    p=$(cat "$PIDF" 2>/dev/null)
    [ -n "$p" ] && kill -0 "$p" 2>/dev/null
}

pilot_state() {
    for d in /proc/[0-9]*; do
        [ "$(cat $d/comm 2>/dev/null)" = pilot ] || continue
        awk '{print $3}' "$d/stat" 2>/dev/null
        return
    done
}

imu_enabled() {
    for d in /sys/bus/iio/devices/icm45600_*; do
        [ -r "$d/buffer/enable" ] || continue
        cat "$d/buffer/enable"
        return
    done
    echo missing
}

uptime_s() {
    cut -d. -f1 /proc/uptime
}

decide() {
    if airmouse_running; then echo skip; return; fi
    if pidof phost >/dev/null 2>&1; then echo skip; return; fi
    if [ "$(uptime_s)" -lt "$BOOT_GRACE" ]; then echo skip; return; fi
    if [ -f /tmp/menu.open ]; then echo off; return; fi
    st=$(pilot_state)
    case "$st" in
        T|Z) echo off ;;
        "") echo skip ;;
        *) echo on ;;
    esac
}

apply() {
    want=$1
    cur=$(imu_enabled)
    case "$want" in
    skip) return ;;
    off)
        [ "$cur" = "0" ] && return
        [ "$DRY" = 1 ] && return
        "$B/sensors.sh" off >/dev/null 2>&1
        ;;
    on)
        [ "$cur" = "1" ] && return
        [ "$DRY" = 1 ] && return
        "$B/sensors.sh" on 800 >/dev/null 2>&1
        ;;
    esac
}

if [ "$1" = "--once" ]; then
    w=$(decide)
    echo "decide=$w imu=$(imu_enabled) pilot=$(pilot_state) up=$(uptime_s)s menu=$([ -f /tmp/menu.open ] && echo open || echo closed) airmouse=$(airmouse_running && echo yes || echo no)"
    apply "$w"
    exit 0
fi

while :; do
    w=$(decide)
    apply "$w"
    sleep "$SLEEP"
done
