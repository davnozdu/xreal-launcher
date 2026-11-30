#!/bin/sh
# cpufreqd.sh - let the CPU clock follow the load instead of sitting at a fixed 1272 MHz.
#
# The vendor boot script (/etc/init.d/start_config_sys_clk.sh) leaves the
# "performance" governor at 1272 MHz, so the glasses run at that clock even when
# idle. The kernel already has load-following governors and scales the core
# voltage with the clock (cpufreq-dt + OPP table), so this daemon only picks the
# governor and the range, and the kernel does the rest within milliseconds:
#
#   no DP video (idle, launcher, our player)  ondemand  408..1272 MHz, up_threshold 90
#   DP video from a host                      vendor: performance @ 1272 MHz
#
# The ceiling stays at the vendor's 1272 MHz: with 1584 (the vendor "over" mode)
# a 1080p stream ran at 1584 the whole time and was not faster - the frame
# submit waits for the display, not for the CPU (measured 149/149 frames both
# ways, ~36 ms prepare+submit). With DP video Pilot
# keeps the CPU busy enough that schedutil sat at 1584 MHz all the time (more
# power than before, measured), while the vendor tuned Pilot for 1272 MHz; that
# mode is left exactly as the vendor set it.
# Governor choice is measured (15 s idle, no DP, ceiling 1272): schedutil and
# conservative sat at 1272 MHz 100% of the time - Pilot, mpp_service and the
# 1 kHz IMU interrupt wake the cores often enough to look busy - while ondemand
# with up_threshold 90 stayed at 600-888 MHz (mostly ~700) and still jumps to
# the ceiling as soon as a core is really loaded.
# The player lowers scaling_max_freq itself during steady playback; the daemon
# sets the ceiling only when the mode changes, so the two do not fight.
#
# Disable: touch /usrdata/opt/cpufreq.off (restores performance @ 1272 MHz).
B=/usrdata/opt
P=/sys/devices/system/cpu/cpufreq/policy0
DP_FPS=/sys/devices/platform/soc/a0a0000.dp/dprx_video_attrs/fps
LOG=$B/var/log/cpufreq.log
IDLE_MIN=408000
MAX=1272000
VENDOR_MAX=1272000

set_range() {   # set_range <governor> <min> <max>
    # widen first, then narrow, so min never exceeds max on the way
    echo "$3" > $P/scaling_max_freq 2>/dev/null
    echo "$2" > $P/scaling_min_freq 2>/dev/null
    echo "$1" > $P/scaling_governor 2>/dev/null
    if [ "$1" = ondemand ]; then   # tunables are per policy or global, depending on the kernel
        echo 90 > $P/ondemand/up_threshold 2>/dev/null ||
            echo 90 > /sys/devices/system/cpu/cpufreq/ondemand/up_threshold 2>/dev/null
    fi
}

mode=""
while true; do
    if [ -e "$B/cpufreq.off" ]; then
        want=vendor
    else
        fps=$(cat "$DP_FPS" 2>/dev/null)
        if [ "${fps:-0}" -gt 0 ] 2>/dev/null; then want=dp; else want=idle; fi
    fi
    # Pilot or another tool may put "performance" back: re-apply on any drift
    gov=$(cat $P/scaling_governor 2>/dev/null)
    if [ "$want" != "$mode" ] || { [ "$want" = idle ] && [ "$gov" != ondemand ]; }; then
        case "$want" in
            idle)       set_range ondemand $IDLE_MIN $MAX ;;
            dp|vendor)  echo 100000 > $P/scaling_min_freq 2>/dev/null
                        echo $VENDOR_MAX > $P/scaling_max_freq 2>/dev/null
                        echo performance > $P/scaling_governor 2>/dev/null ;;
        esac
        [ "$want" != "$mode" ] && echo "$(cut -d' ' -f1 /proc/uptime) $want" >> "$LOG"
        mode=$want
        [ "$want" = vendor ] && exit 0
    fi
    sleep 2
done
