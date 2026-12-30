#!/bin/sh
# Runs cpufreqd.sh's heat logic against a fake sysfs.
set -u
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p $T/p $T/adc $T/proc $T/b/var/log
export B=$T/b P=$T/p TH_SOC=$T/soc TH_ADC=$T/adc TH_CONF=$T/conf TH_OUT=$T/out TH_PROC=$T/proc CPUFREQD_LIB=1
echo 1246 > $T/adc/in_voltage2_raw; echo 1601 > $T/adc/in_voltage3_raw
echo "cpu 10 0 10 100 0 0 0 0" > $T/proc/stat; echo "cpu_temp_limit=60" > $T/conf
echo 100000 > $P/scaling_min_freq; echo 1584000 > $P/scaling_max_freq; echo performance > $P/scaling_governor
. "$(dirname "$0")/../device/opt/cpufreqd.sh"
fail=0
at() { echo "$1.00 1" > $T/proc/uptime; echo $2 > $T/soc; therm_tick; }
ck() { read m < $P/scaling_max_freq; [ "$m" = "$1" ] && [ "$TH_CAP" = "$2" ] && echo "ok   $3" || { echo "FAIL $3: max=$m cap=$TH_CAP want $1 $2"; fail=1; }; }
mode=dp; ceil=high
at 50 90;  ck 1584000 0 "boot is never throttled"
ceil=settle; at 100 90; ck 1584000 0 "nor a settling link"; ceil=high
at 120 59; ck 1584000 0 "below the limit"
at 130 60; ck 1272000 1272000 "one step at the limit"
at 140 61; ck 1272000 1272000 "hold between steps"
at 150 61; ck 1128000 1128000 "second step"
at 170 61; ck 1008000 1008000 "third step"
at 200 65; ck 1008000 1008000 "floor for films"
at 230 66; ck 792000 792000 "below the floor only when far over"
set_range performance 1008000 1584000; ck 792000 792000 "a mode change stays capped"
[ "$(cat $P/scaling_min_freq)" = 792000 ] && echo "ok   min follows" || { echo "FAIL min"; fail=1; }
at 260 58; ck 792000 792000 "dead band"
at 270 56; ck 1008000 1008000 "one step back"
[ "$(cat $P/scaling_min_freq)" = 1008000 ] && echo "ok   min restored" || { echo "FAIL min back"; fail=1; }
echo 1584000 > $P/scaling_max_freq; at 280 58; ck 1008000 1008000 "player's own write is held"
echo 504000 > $P/scaling_max_freq; at 300 50; ck 504000 1128000 "unworn 504 is left alone"
at 330 50; at 360 50; ck 504000 0 "released without touching it"
set_range performance 100000 1584000; at 390 62; ck 1272000 1272000 "again"
echo "cpu_temp_limit=0" > $T/conf; at 400 90; ck 1584000 0 "limit off gives the clock back"
echo garbage > $T/soc; echo "500.0 1" > $T/proc/uptime; therm_tick; ck 1584000 0 "bad sensor ignored"
set -- $(cat $T/out); [ "$2 $3" = "49 37" ] || [ "$2 $3" = "48 37" ] && echo "ok   NTC $2 $3" || { echo "FAIL ntc $*"; fail=1; }
at 510 50; [ ! -e $T/b/var/log/temp.tsv ] && [ ! -e $T/b/var/temp-history.tsv ] && echo "ok   no log unless switched on" || { echo "FAIL log written"; fail=1; }
: > $T/b/var/debug-logs; for i in $(seq 31); do at $((600 + i * 10)) 50; done
[ -s $T/b/var/log/temp.tsv ] && [ ! -e $T/b/var/temp-history.tsv ] && echo "ok   the switch logs to RAM only" || { echo "FAIL switch"; fail=1; }
: > $T/b/var/log-on-flash; for i in $(seq 31); do at $((1000 + i * 10)) 50; done
[ -s $T/b/var/temp-history.tsv ] && echo "ok   history with log-on-flash" || { echo "FAIL history"; fail=1; }
exit $fail
