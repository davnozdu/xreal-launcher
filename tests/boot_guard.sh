#!/bin/bash
# boot-guard.sh with fake tools: short boots, the way out of rescue mode, a switch that kills.
R=$(mktemp -d); trap 'rm -rf "$R"' EXIT; mkdir -p $R/v/log $R/tmp $R/bin
sed -e "s#^V=.*#V=$R/v#" -e "s#/tmp/#$R/tmp/#g" -e "s#/proc/uptime#$R/up#" -e "s#^CONF=.*#CONF=$R/conf#" \
    -e "s#^FPS=.*#FPS=$R/bin/fps#" -e "s#^EDID=.*#EDID=$R/bin/edid#" device/opt/bin/boot-guard.sh > $R/g.sh
echo "30 1" > $R/up; echo on > $R/tmp/dp.mode; echo dp_hz=120 > $R/conf
printf '#!/bin/sh\necho 60\n' > $R/bin/fps
printf '#!/bin/sh\necho "$1" >> '$R'/sets\n[ -e '$R'/die ] && kill -9 $PPID\nexit 0\n' > $R/bin/edid
printf '#!/bin/sh\n[ ! -e '$R'/dead ]\n[ ! -e '$R'/dead ] && echo 7\n' > $R/bin/pidof
printf '#!/bin/sh\nexec /bin/sleep 0.05\n' > $R/bin/sleep
chmod +x $R/bin/*; export PATH=$R/bin:$PATH
g() { sh $R/g.sh "$@" >/dev/null 2>&1; }
fail() { echo "FAIL: $*"; ls $R/v; cat $R/v/log/*; exit 1; }
sets() { cat $R/sets 2>/dev/null | tr '\n' ' '; }
g mark; g mark; [ ! -e $R/v/RESCUE ] || fail early; g mark; [ -e $R/v/RESCUE ] || fail "no rescue after 3"
g survive 1; [ ! -e $R/v/RESCUE ] && [ ! -e $R/v/RESCUE.retry ] && [ "$(sets)" = "4 " ] || fail "rescue did not heal"
[ "$(cat $R/v/boot-attempts $R/v/dp-boot-count | tr -d '\n')" = 00 ] || fail counters
g mark; g ok; g mark; g ok; g mark; [ ! -e $R/v/RESCUE ] || fail "reboots on purpose were counted"
rm -f $R/sets; g survive 0; [ -z "$(sets)" ] || fail "a normal boot switched"
# the switch itself kills the glasses: twice, then never again
touch $R/v/RESCUE $R/die; g survive 1; g survive 1; g survive 1
[ "$(sets)" = "4 4 " ] && [ -e $R/v/RESCUE ] || fail "crash loop: $(sets)"
# DP off (menu, test): waits; a mode chosen by hand wins
rm -f $R/die $R/sets $R/v/RESCUE.retry; echo off > $R/tmp/dp.mode; sh $R/g.sh survive 1 & /bin/sleep 0.5; [ -z "$(sets)" ] || fail "switched with DP off"
echo on > $R/tmp/dp.mode; wait; [ "$(sets)" = "4 " ] || fail "no switch after DP came back"
rm -f $R/sets; touch $R/v/RESCUE; echo off > $R/tmp/dp.mode; sh $R/g.sh survive 1 & /bin/sleep 0.2; echo 3 > $R/tmp/dp-edid.want; wait
[ -z "$(sets)" ] && [ ! -e $R/v/RESCUE ] || fail "hand choice"
# no dpgdc: not healthy
g mark; touch $R/dead; g survive 0; [ "$(cat $R/v/boot-attempts)" != 0 ] || fail "dead boot counted as good"
echo "boot_guard: ok"
