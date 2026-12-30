#!/bin/sh
# cpufreqd.sh - CPU clock follows the task instead of sitting at a fixed 1272 MHz.
#
# The vendor boot script (/etc/init.d/start_config_sys_clk.sh) leaves the
# "performance" governor at 1272 MHz, so the glasses run at that clock even when
# idle. The kernel already has load-following governors and the OPP table scales
# the core voltage with the clock, so this daemon only picks governor/range and
# lets the kernel do the rest.
#
#   no DP video (boot, link negotiation)       performance @ 1272  (vendor state)
#   DP video, first seconds after it appears   performance @ 1272  (settle)
#   DP video, pilot calm (plain 2D picture)    performance @ 504   (vendor "low")
#   DP video, depth conversion active         performance @ 1008 minimum
#   DP video, pilot loaded (AI HDR, 2D->3D)    performance @ 1584  (vendor "over")
#
# Never throttle while the link is being negotiated. The old policy ran
# `ondemand 408..1272` whenever no DP video was present - which is exactly the
# window in which a host has just been plugged in and the USB gadget / DP sink
# bring-up runs. Measured with a phone: the glasses stopped being enumerated
# (the phone saw a partner on CC but no device and no DP alt mode, the lenses
# stayed dark, only a replug helped) and the failure disappeared the moment the
# daemon was switched off with vendor 1272. With a Mac the same glasses always
# worked, because macOS renegotiates patiently where the phone gives up. So the
# no-DP state stays at the vendor clock and the saving happens only after the
# picture is up and has been stable for `settle` seconds.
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
# No load-following governor is used: measured earlier, schedutil and
# conservative sat at 1272 MHz 100% of the time (Pilot, mpp_service and the
# 1 kHz IMU interrupt look busy constantly) while ondemand dropped to 600-888 -
# and ondemand in the no-DP window is what broke the phone link, so the clock is
# now only ever switched between the explicit vendor steps (504 / 1272 / 1584).
# The player lowers scaling_max_freq itself during steady playback; the daemon
# sets the ceiling only on a decision, so the two do not fight.
#
# Knobs, optional, in /usrdata/opt/cpufreq.conf (shell syntax, e.g. dp_max=504000):
#   dp_max     ceiling for plain DP video       (default 504000)
#   dp_high    ceiling when pilot is loaded     (default 1584000)
#   load_high  pilot ticks/s that lift it       (default 85, = % of one core)
#   load_low   pilot ticks/s that lower it      (default 45)
#   drop_secs  how long it must stay low        (default 6)
#   settle     seconds at 1272 after DP appears (default 8)
#   swap_high  swap pages/s that count as load  (default 48, ~192 kB/s)
#   swap_on    0 disables the swap rule entirely
#
# Swap rule (zram): compressing on swap-out and decompressing on swap-in is CPU
# work done by the kernel, invisible in pilot's own tick counter.  Without it a
# box that starts swapping stays pinned at the 504 MHz ceiling and the fault
# that needs the page waits on a decompression running at a fifth of the clock.
# So pswpin+pswpout are sampled every tick and a busy swap lifts the ceiling the
# same way a loaded pilot does (and holds it SWAP_QUIET ticks after it stops).
#
# Heat (2026-12-24): the kernel has no thermal framework (CONFIG_THERMAL=n) and Pilot's
# own temperature watcher is gone in Pilot-free mode, so nothing looked at the heat.
# therm_tick reads the SoC sensor and the two board NTCs every TH_SECS and
#   - publishes "soc ntc1 ntc2 cap_khz limit" in /tmp/xreal-temp (the menus show it),
#   - with Debug Logs on (var/debug-logs) logs every sample to var/log/temp.tsv (RAM), and with
#     var/log-on-flash as well a 5-minute summary to var/temp-history.tsv, so clock and comfort can be compared (tools: tempstat.sh),
#   - holds the SoC at cpu_temp_limit from /usrdata/xreal_launcher.conf (deg C, 0 = off,
#     default TH_DEF): at the limit the clock ceiling goes one step down every TH_HOLD s,
#     TH_BACK degrees below it one step up. The floor is 1008 MHz (films, 2D->3D stay
#     smooth); only TH_HARD degrees over the limit allows 792.
# It never acts in the first 90 s of uptime nor while the DP link settles.
#
# Disable: touch /usrdata/opt/cpufreq.off (restores performance @ 1272 MHz).
B=${B:-/usrdata/opt}
P=${P:-/sys/devices/system/cpu/cpufreq/policy0}
TH_SOC=${TH_SOC:-/sys/devices/platform/soc/a118000.temperature/temperature/in_temp_scale}
TH_ADC=${TH_ADC:-/sys/devices/platform/soc/a116000.adc/saradc}
TH_CONF=${TH_CONF:-/usrdata/xreal_launcher.conf}
TH_OUT=${TH_OUT:-/tmp/xreal-temp}
TH_PROC=${TH_PROC:-/proc}
TH_DEF=58              # the vendor's danger_temperature
TH_SECS=10
TH_HOLD=20
TH_BACK=4
TH_HARD=6
LOG=$B/var/log/cpufreq.log
MAX=1272000
VENDOR_MAX=1272000
DP_MAX=504000
DP_MIN=100000
DP_HIGH=1584000
LOAD_HIGH=85
LOAD_LOW=45
DROP_SECS=6
SETTLE=8
IDLE_LOW=792000        # menu / light apps without DP, once the boot has settled
SWAP_HIGH=48           # swap pages/s (pswpin+pswpout) that count as load
SWAP_QUIET=3           # quiet ticks before the swap boost is released
SWAP_ON=1
IDLE_SETTLE_UP=90      # uptime (s) before the menu ceiling: the boot keeps the vendor clock
[ -r "$B/cpufreq.conf" ] && . "$B/cpufreq.conf"
for v in DP_MAX DP_HIGH LOAD_HIGH LOAD_LOW DROP_SECS SETTLE MAX SWAP_HIGH SWAP_QUIET; do
    eval "x=\$$v"
    case "$x" in ''|*[!0-9]*) eval "$v=\$VENDOR_MAX" ;; esac
done

set_range() {   # set_range <governor> <min> <max>
    TH_WMIN=$2; TH_WANT=$3
    sr_min=$2; sr_max=$3
    if [ "$TH_CAP" -gt 0 ]; then
        [ "$sr_max" -gt "$TH_CAP" ] && sr_max=$TH_CAP
        [ "$sr_min" -gt "$TH_CAP" ] && sr_min=$TH_CAP
    fi
    # widen first, then narrow, so min never exceeds max on the way
    echo "$sr_max" > $P/scaling_max_freq 2>/dev/null
    echo "$sr_min" > $P/scaling_min_freq 2>/dev/null
    echo "$sr_max" > $P/scaling_max_freq 2>/dev/null
    echo "$1" > $P/scaling_governor 2>/dev/null
}

note() { echo "$(cut -d' ' -f1 /proc/uptime) $*" >> "$LOG"; }

TH_CAP=0; TH_WANT=0; TH_WMIN=100000; TH_T=-1000; TH_CHG=-1000
TH_N=0; TH_SUM=0; TH_MAX=0; TH_LSUM=0; TH_FSUM=0; TH_LINES=0; TH_PB=""; TH_PT=0

ntc_c() {   # ntc_c <raw> -> NTC, deg C. libtemperature.so's own table at 5-degree points
    NTC=0; nt_c=0; nt_hi=3014
    for nt_lo in 2836 2652 2461 2268 2077 1885 1701 1528 1367 1217 1080 957 846 750 664 586 518 459 407 361; do
        if [ "$1" -gt "$nt_lo" ]; then
            NTC=$(( nt_c + (nt_hi - $1) * 5 / (nt_hi - nt_lo) )); [ "$NTC" -lt 0 ] && NTC=0
            return
        fi
        nt_c=$((nt_c + 5)); nt_hi=$nt_lo
    done
    NTC=100
}

therm_cap() {   # therm_cap <new cap or 0>: move the ceiling, touch only what the cap decides
    old=$TH_CAP; TH_CAP=$1
    read cur < $P/scaling_max_freq
    if [ "$TH_CAP" -gt 0 ] && [ "$cur" -gt "$TH_CAP" ]; then
        [ "$cur" -gt "$TH_WANT" ] && TH_WANT=$cur
        read mn < $P/scaling_min_freq
        [ "$mn" -gt "$TH_CAP" ] && { TH_WMIN=$mn; echo "$TH_CAP" > $P/scaling_min_freq; }
        echo "$TH_CAP" > $P/scaling_max_freq
    elif [ "$old" -gt 0 ] && [ "$cur" = "$old" ] && [ "$TH_WANT" -gt "$old" ]; then
        # still at our old cap: give back what was asked for, up to the new one.
        # Any other value was written by the player or the unworn power save: leave it.
        new=$TH_WANT; [ "$TH_CAP" -gt 0 ] && [ "$new" -gt "$TH_CAP" ] && new=$TH_CAP
        echo "$new" > $P/scaling_max_freq
        [ "$TH_WMIN" -le "$new" ] && echo "$TH_WMIN" > $P/scaling_min_freq
    fi
}

therm_tick() {
    read up x < $TH_PROC/uptime; up=${up%%.*}
    [ $((up - TH_T)) -ge "$TH_SECS" ] || return 0
    TH_T=$up
    [ -r "$TH_SOC" ] && [ -r "$TH_ADC/in_voltage2_raw" ] && [ -r "$TH_ADC/in_voltage3_raw" ] || return 0
    read soc < "$TH_SOC"; read r1 < $TH_ADC/in_voltage2_raw; read r2 < $TH_ADC/in_voltage3_raw
    for x in "$soc" "$r1" "$r2"; do case "$x" in ''|*[!0-9]*) return 0 ;; esac; done
    [ "$soc" -gt 0 ] && [ "$soc" -lt 126 ] || return 0      # a failed read is not a temperature
    ntc_c "$r1"; n1=$NTC; ntc_c "$r2"; n2=$NTC
    limit=$TH_DEF
    if [ -r "$TH_CONF" ]; then
        while IFS='=' read k v; do [ "$k" = cpu_temp_limit ] && limit=$v; done < "$TH_CONF"
    fi
    case "$limit" in ''|*[!0-9]*) limit=$TH_DEF ;; esac
    [ "$limit" -gt 0 ] && [ "$limit" -lt 45 ] && limit=45
    read x us ni sy id io ir so x < $TH_PROC/stat
    bs=$((us + ni + sy + ir + so)); tt=$((bs + id + io)); load=0
    [ -n "$TH_PB" ] && [ "$tt" -gt "$TH_PT" ] && load=$(( (bs - TH_PB) * 100 / (tt - TH_PT) ))
    TH_PB=$bs; TH_PT=$tt

    if [ "$limit" = 0 ]; then
        [ "$TH_CAP" -gt 0 ] && { therm_cap 0; note "therm off"; }
    elif [ "$up" -ge 90 ] && [ "$ceil" != settle ]; then
        if [ $((up - TH_CHG)) -ge "$TH_HOLD" ]; then
            next=$TH_CAP
            if [ "$soc" -ge "$limit" ]; then
                case "$TH_CAP" in
                    0) next=1272000 ;;
                    1272000) next=1128000 ;;
                    1128000) next=1008000 ;;
                    1008000) [ "$soc" -ge $((limit + TH_HARD)) ] && next=792000 ;;
                esac
            elif [ "$soc" -le $((limit - TH_BACK)) ]; then
                case "$TH_CAP" in
                    792000) next=1008000 ;;
                    1008000) next=1128000 ;;
                    1128000) next=1272000 ;;
                    1272000) next=0 ;;
                esac
            fi
            if [ "$next" != "$TH_CAP" ]; then
                note "therm soc=$soc limit=$limit cap=$TH_CAP->$next"
                TH_CHG=$up; therm_cap "$next"
            fi
        fi
        # the player writes the ceiling itself: hold it under the cap
        [ "$TH_CAP" -gt 0 ] && therm_cap "$TH_CAP"
    fi
    read fq < $P/scaling_max_freq
    echo "$soc $n1 $n2 $TH_CAP $limit" > "$TH_OUT"

    [ -e "$B/var/debug-logs" ] || return 0
    TH_LINES=$((TH_LINES + 1))
    if [ "$TH_LINES" -ge 8000 ]; then
        tail -n 4000 $B/var/log/temp.tsv > $B/var/log/temp.tsv.n && mv -f $B/var/log/temp.tsv.n $B/var/log/temp.tsv
        TH_LINES=4000
    fi
    echo "$up	${mode:-boot}	$((fq / 1000))	$load	$soc	$n1	$n2	$((TH_CAP / 1000))" >> $B/var/log/temp.tsv
    TH_N=$((TH_N + 1)); TH_SUM=$((TH_SUM + soc)); TH_LSUM=$((TH_LSUM + load)); TH_FSUM=$((TH_FSUM + fq / 1000))
    [ "$soc" -gt "$TH_MAX" ] && TH_MAX=$soc
    if [ "$TH_N" -ge 30 ]; then
        h=$B/var/temp-history.tsv; [ -e "$B/var/log-on-flash" ] || h=/dev/null
        echo "$(date +%s)	$up	${mode:-boot}	$((TH_FSUM / TH_N))	$((TH_LSUM / TH_N))	$((TH_SUM / TH_N))	$TH_MAX	$n1	$n2	$((TH_CAP / 1000))" >> $h
        [ "$h" != /dev/null ] && [ "$(wc -l < $h)" -gt 3000 ] && tail -n 2000 $h > $h.n && mv -f $h.n $h
        TH_N=0; TH_SUM=0; TH_MAX=0; TH_LSUM=0; TH_FSUM=0
    fi
    return 0
}

swap_pages() {
    # total swap pages in + out since boot; delta over time is the rate
    awk '/^pswpin /{s+=$2} /^pswpout /{s+=$2} END{print s+0}' /proc/vmstat 2>/dev/null
}

pilot_ticks() {
    p=$(pidof pilot)
    [ -n "$p" ] || { echo ""; return; }
    awk '{print $14+$15}' /proc/$p/stat 2>/dev/null
}

# Depth conversion is done by dpgdc, so pilot_ticks cannot see this load.
# Keep its CPU clock at least 1008 MHz while the mode is enabled. IRQ-count based
# detection bounced between 504 and 1008 MHz as the NPU interrupt cadence
# varied, making depth-map throughput uneven in motion scenes.
plain_dp_max=$DP_MAX
depth_dp_max=1008000
depth_dp_min=1008000
mode=""
ceil=""
prev=""
lowcnt=0
dp_ticks=0
sp_prev=""
sp_t=""
swapbusy=0
sp_quiet=0
[ "${CPUFREQD_LIB:-0}" = 1 ] && return 0   # tests source the functions only
while true; do
    [ -e "$B/cpufreq.off" ] || therm_tick
    if [ -e "$B/cpufreq.off" ]; then
        want=vendor
    elif pidof xreal_miniplay >/dev/null 2>&1; then
        # The decoder owns the CPU ceiling from startup through seek and teardown.
        # A connected cable may still report 60/120 Hz while DP is paused.
        if [ "$mode" != player ]; then note "player owns clock"; fi
        mode=player
        sleep 1
        continue
    else
        fps=$(/usrdata/opt/bin/dp-fps.sh 2>/dev/null)   # clock-guarded, see dp-fps.sh
        if [ "${fps:-0}" -gt 0 ] 2>/dev/null; then want=dp; else want=idle; fi
        if [ "$want" = dp ]; then
            target=$plain_dp_max
            target_min=100000
            if [ "$plain_dp_max" -lt "$depth_dp_max" ] &&
               [ "$(cat /tmp/dp.mode 2>/dev/null)" = on ] &&
               pidof dpgdc >/dev/null 2>&1 &&
               awk -F= '$1=="depth3d" {d=$2+0} $1=="dp_3d" {s=$2+0}
                        END {exit !(d>=1 && d<=4 && s==0)}' /usrdata/xreal_launcher.conf; then
                target=$depth_dp_max
                target_min=$depth_dp_min
            fi
            if [ "$DP_MAX" != "$target" ] || [ "$DP_MIN" != "$target_min" ]; then
                DP_MAX=$target
                DP_MIN=$target_min
                if [ "$mode" = dp ] && [ "$ceil" = high ]; then
                    # keep the boosted ceiling; only the floor follows the depth mode
                    set_range performance "$DP_MIN" $DP_HIGH
                    note "dp depth profile min=$DP_MIN max=$DP_HIGH (high)"
                elif [ "$mode" = dp ] && [ "$ceil" != settle ]; then
                    set_range performance "$DP_MIN" "$DP_MAX"
                    note "dp depth profile min=$DP_MIN max=$DP_MAX"
                fi
            fi
        fi
    fi

    if [ "$SWAP_ON" = 1 ] && [ -r /proc/vmstat ]; then
        sp=$(swap_pages)
        sp_now=$(cut -d. -f1 /proc/uptime)
        if [ -n "$sp_prev" ] && [ -n "$sp" ]; then
            dt=$(( sp_now - sp_t )); [ "$dt" -gt 0 ] || dt=1
            sprate=$(( (sp - sp_prev) / dt )); [ "$sprate" -lt 0 ] && sprate=0
            if [ "$sprate" -ge "$SWAP_HIGH" ]; then
                swapbusy=1; sp_quiet=0
            elif [ "$swapbusy" = 1 ]; then
                sp_quiet=$((sp_quiet + 1))
                if [ "$sp_quiet" -ge "$SWAP_QUIET" ]; then swapbusy=0; sp_quiet=0; fi
            fi
        fi
        sp_prev=$sp; sp_t=$sp_now
    else
        swapbusy=0
    fi

    if [ "$want" != "$mode" ]; then
        case "$want" in
            idle)   set_range performance 100000 $VENDOR_MAX; ceil=idle; lowcnt=0; sprev="" ;;
            dp)     set_range performance "$DP_MIN" $VENDOR_MAX
                    ceil=settle; lowcnt=0; dp_ticks=0 ;;
            vendor) echo 100000 > $P/scaling_min_freq 2>/dev/null
                    echo $VENDOR_MAX > $P/scaling_max_freq 2>/dev/null
                    echo performance > $P/scaling_governor 2>/dev/null ;;
        esac
        note "$want"
        mode=$want
        prev=""
        [ "$want" = vendor ] && exit 0
    elif [ "$want" = idle ] && [ "$(cat $P/scaling_governor 2>/dev/null)" != performance ]; then
        set_range performance 100000 $VENDOR_MAX; ceil=idle; note idle-reapply
    elif [ "$want" = idle ]; then
        # No DP: after the boot, a 792 MHz ceiling in the menu, 1272 under load (>LOAD_HIGH %
        # of all cores), back after DROP_SECS quiet seconds. Hands off while the player runs
        # (it sets its own limits) and while the launcher's unworn power save holds 504 MHz.
        up=$(cut -d. -f1 /proc/uptime)
        cur=$(cat $P/scaling_max_freq 2>/dev/null)
        if [ "$up" -lt "$IDLE_SETTLE_UP" ] || pidof xreal_miniplay >/dev/null 2>&1 ||
           { [ "$cur" -lt "$IDLE_LOW" ] 2>/dev/null; }; then
            [ "$ceil" = idle ] || note "idle-handsoff max=$cur"
            ceil=idle; sprev=""; sleep 2; continue
        fi
        set -- $(head -1 /proc/stat)
        busy=$(( $2 + $3 + $4 + $7 + $8 )); total=$(( busy + $5 + $6 ))
        if [ "$swapbusy" = 1 ] && [ "$ceil" != high ]; then
            set_range performance 100000 $VENDOR_MAX; ceil=high; lowcnt=0; note "idle-high swap"
        elif [ "$swapbusy" = 1 ]; then
            lowcnt=0
        fi
        if [ -n "$sprev" ]; then
            dt=$(( total - stot )); [ "$dt" -gt 0 ] || dt=1
            load=$(( (busy - sbusy) * 100 / dt ))
            if [ "$ceil" != high ] && [ "$load" -ge "$LOAD_HIGH" ]; then
                set_range performance 100000 $VENDOR_MAX; ceil=high; lowcnt=0; note "idle-high load=$load%"
            elif [ "$ceil" = idle ]; then
                set_range performance 100000 $IDLE_LOW; ceil=low; lowcnt=0; note "idle-low (menu) load=$load%"
            elif [ "$ceil" = high ] && [ "$load" -le "$LOAD_LOW" ]; then
                lowcnt=$((lowcnt + 1))
                if [ "$lowcnt" -ge "$DROP_SECS" ]; then
                    set_range performance 100000 $IDLE_LOW; ceil=low; lowcnt=0; note "idle-low load=$load%"
                fi
            elif [ "$ceil" = high ]; then
                lowcnt=0
            fi
        fi
        sprev=1; sbusy=$busy; stot=$total
        sleep 1; continue
    elif [ "$want" = dp ]; then
        if [ "$ceil" = settle ]; then
            # keep the vendor clock until the link and pilot have settled
            dp_ticks=$((dp_ticks + 1))
            if [ "$dp_ticks" -ge "$SETTLE" ]; then
                set_range performance "$DP_MIN" $DP_MAX; ceil=low; note "dp-low settle"
            fi
            prev=$(pilot_ticks)
            sleep 1
            continue
        fi
        if [ "$swapbusy" = 1 ] && [ "$ceil" = low ]; then
            set_range performance "$DP_MIN" $DP_HIGH; ceil=high; lowcnt=0; note "dp-high swap"
        elif [ "$swapbusy" = 1 ]; then
            lowcnt=0
        fi
        # pilot's own CPU time decides the ceiling (see the table above)
        t=$(pilot_ticks)
        if [ -n "$t" ] && [ -n "$prev" ]; then
            load=$((t - prev))
            if [ "$ceil" = low ] && [ "$load" -ge "$LOAD_HIGH" ]; then
                set_range performance "$DP_MIN" $DP_HIGH; ceil=high; lowcnt=0
                note "dp-high load=$load"
            elif [ "$ceil" = high ] && [ "$load" -le "$LOAD_LOW" ]; then
                lowcnt=$((lowcnt + 1))
                if [ "$lowcnt" -ge "$DROP_SECS" ]; then
                    set_range performance "$DP_MIN" $DP_MAX; ceil=low; lowcnt=0
                    note "dp-low load=$load"
                fi
            else
                lowcnt=0
            fi
        elif [ -z "$t" ] && [ "$ceil" = high ]; then
            # pilot is gone (no camera/3D path at all): nothing to measure load
            # from, so the boost has to expire on its own or it sticks forever.
            lowcnt=$((lowcnt + 1))
            if [ "$lowcnt" -ge "$DROP_SECS" ] && [ "$swapbusy" != 1 ]; then
                set_range performance "$DP_MIN" $DP_MAX; ceil=low; lowcnt=0
                note "dp-low nopilot"
            fi
        fi
        prev=$t
    fi
    if [ "$want" = idle ]; then sleep 10; elif [ "$ceil" = low ]; then sleep 3; else sleep 1; fi
done
