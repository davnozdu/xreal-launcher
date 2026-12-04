#!/bin/sh
# sensors.sh off | on [rate]
# The IMU (ICM-45686 on SPI) and the magnetometer (MMC5603 on I2C5) keep a
# 400-800 Hz interrupt storm going even when nothing reads them: measured 12 % of
# core 1 for the IMU, 3 % of core 3 for the magnetometer, plus the shared spi1
# handler. Only AirMouse (and 3DoF) need them, so the shell turns them off.
S=/sys/bus/iio/devices
IMU=$(ls -d $S/icm45600_* 2>/dev/null | head -1)
MAG=$S/mmc5603

case "$1" in
off)
    [ -n "$IMU" ] && {
        echo 0 > "$IMU/buffer/enable" 2>/dev/null
        echo 0 > "$IMU/in_accel_enable" 2>/dev/null
        echo 0 > "$IMU/in_anglvel_enable" 2>/dev/null
    }
    [ -d "$MAG" ] && echo 0 > "$MAG/buffer/enable" 2>/dev/null
    echo "sensors: off"
    ;;
on)
    RATE=${2:-800}
    [ -n "$IMU" ] && {
        echo 1 > "$IMU/buffer/enable" 2>/dev/null
        echo 1 > "$IMU/in_high_res_mode" 2>/dev/null
        echo 4 > "$IMU/in_accel_scale" 2>/dev/null
        echo "$RATE" > "$IMU/in_accel_rate" 2>/dev/null
        echo "$RATE" > "$IMU/in_anglvel_rate" 2>/dev/null
        echo 1 > "$IMU/in_accel_enable" 2>/dev/null
        echo 1 > "$IMU/in_anglvel_enable" 2>/dev/null
    }
    [ -d "$MAG" ] && echo 1 > "$MAG/buffer/enable" 2>/dev/null
    echo "sensors: on at ${RATE} Hz"
    ;;
*)
    echo "usage: sensors.sh off | on [rate]" >&2
    exit 2
    ;;
esac
