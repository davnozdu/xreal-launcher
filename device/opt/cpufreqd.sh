#!/bin/sh
# cpufreqd.sh - CPU clock follows the task instead of sitting at a fixed 1272 MHz.
#
# The vendor boot script (/etc/init.d/start_config_sys_clk.sh) leaves the
# "performance" governor at 1272 MHz, so the glasses run at that clock even when
# idle. The kernel already has load-following governors and the OPP table scales
# the core voltage with the clock, so this daemon only picks governor/range and
# lets the kernel do the rest.
#
#   no DP video (idle, launcher, our player)   ondemand 408..1272, up_threshold 90
#   DP video, pilot calm (plain 2D picture)    performance @ 504   (vendor "low")
#   DP video, pilot loaded (AI HDR, 2D->3D)    performance @ 1584  (vendor "over")
#
# Measured on the device with a 1080p60 host picture (10 s and 25 s dwells,
# pilot's CPU and the UAC capture sampled once a second):
#
#   MHz   pilot (of one core)   audio          verdict
#   1272        29 %           48000/s exact   baseline, plain 2D DP
#    696        42 %           no resets       fine
#    600        47 %           no resets       fine
#    504        54 %           no resets       fine, ~2x headroom
#    408        65 %           no resets       fine, at the edge
#    300        82 %           no resets       too close to the ceiling
#    200       >100 %          buffer reset    judder
#    100         -             -               watchdog power cycle
#
# AI HDR is the other extreme: with hdr_type 1 pilot burns 288 % of a core on the
# same 1080p60 input, and it does NOT ask for a higher clock itself
# (scaling_max_freq stayed at 1272, the `over` mode in /etc/cpu_frequency.conf was
# never requested; 1584 measured the same 284 ticks/s, i.e. the work is the same,
# only the headroom differs). So the ceiling cannot follow the DP signal alone:
# this daemon watches pilot's own CPU time and lifts the ceiling when the load
# needs it. A calm 2D picture sits at 28-54 ticks/s depending on the clock, AI HDR
# goes past 280, so the thresholds are far apart.
#
# Governor choice is measured (15 s idle, no DP, ceiling 1272): schedutil and
# conservative sat at 1272 MHz 100% of the time - Pilot, mpp_service and the
# 1 kHz IMU interrupt wake the cores often enough to look busy - while ondemand
# with up_threshold 90 stayed at 600-888 MHz (mostly ~700) and still jumps to
# the ceiling as soon as a core is really loaded.
# The player lowers scaling_max_freq itself during steady playback; the daemon
# sets the ceiling only on a decision, so the two do not fight.
#
# Knobs, optional, in /usrdata/opt/cpufreq.conf (shell syntax, e.g. dp_max=504000):
#   dp_max     ceiling for plain DP video       (default 504000)
#   dp_high    ceiling when pilot is loaded     (default 1584000)
#   load_high  pilot ticks/s that lift it       (default 85, = % of one core)
#   load_low   pilot ticks/s that lower it      (default 45)
#   drop_secs  how long it must stay low        (default 6)
#   idle_min   floor of the idle ondemand range (default 408000)
#
# Disable: touch /usrdata/opt/cpufreq.off (restores performance @ 1272 MHz).
B=/usrdata/opt
P=/sys/devices/system/cpu/cpufreq/policy0
DP_FPS=/sys/devices/platform/soc/a0a0000.dp/dprx_video_attrs/fps
LOG=$B/var/log/cpufreq.log
IDLE_MIN=408000
MAX=1272000
VENDOR_MAX=1272000
DP_MAX=504000
DP_HIGH=1584000
LOAD_HIGH=85
LOAD_LOW=45
DROP_SECS=6
[ -r "$B/cpufreq.conf" ] && . "$B/cpufreq.conf"
for v in DP_MAX DP_HIGH LOAD_HIGH LOAD_LOW DROP_SECS IDLE_MIN MAX; do
    eval "x=\$$v"
    case "$x" in ''|*[!0-9]*) eval "$v=\$VENDOR_MAX" ;; esac
done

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

note() { echo "$(cut -d' ' -f1 /proc/uptime) $*" >> "$LOG"; }

pilot_ticks() {
    p=$(pidof pilot)
    [ -n "$p" ] || { echo ""; return; }
    awk '{print $14+$15}' /proc/$p/stat 2>/dev/null
}

mode=""
ceil=""
prev=""
lowcnt=0
while true; do
    if [ -e "$B/cpufreq.off" ]; then
        want=vendor
    else
        fps=$(cat "$DP_FPS" 2>/dev/null)
        if [ "${fps:-0}" -gt 0 ] 2>/dev/null; then want=dp; else want=idle; fi
    fi

    if [ "$want" != "$mode" ]; then
        case "$want" in
            idle)   set_range ondemand $IDLE_MIN $MAX; ceil=idle ;;
            dp)     set_range performance 100000 $DP_MAX; ceil=low; lowcnt=0 ;;
            vendor) echo 100000 > $P/scaling_min_freq 2>/dev/null
                    echo $VENDOR_MAX > $P/scaling_max_freq 2>/dev/null
                    echo performance > $P/scaling_governor 2>/dev/null ;;
        esac
        note "$want"
        mode=$want
        prev=""
        [ "$want" = vendor ] && exit 0
    elif [ "$want" = idle ] && [ "$(cat $P/scaling_governor 2>/dev/null)" != ondemand ]; then
        set_range ondemand $IDLE_MIN $MAX; ceil=idle; note idle-reapply
    elif [ "$want" = dp ]; then
        # pilot's own CPU time decides the ceiling (see the table above)
        t=$(pilot_ticks)
        if [ -n "$t" ] && [ -n "$prev" ]; then
            load=$((t - prev))
            if [ "$ceil" = low ] && [ "$load" -ge "$LOAD_HIGH" ]; then
                set_range performance 100000 $DP_HIGH; ceil=high; lowcnt=0
                note "dp-high load=$load"
            elif [ "$ceil" = high ] && [ "$load" -le "$LOAD_LOW" ]; then
                lowcnt=$((lowcnt + 1))
                if [ "$lowcnt" -ge "$DROP_SECS" ]; then
                    set_range performance 100000 $DP_MAX; ceil=low; lowcnt=0
                    note "dp-low load=$load"
                fi
            else
                lowcnt=0
            fi
        fi
        prev=$t
    fi
    sleep 1
done
