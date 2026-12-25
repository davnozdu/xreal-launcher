#!/bin/bash
# dp-edid.sh with fake tools: presses during a running switch, and a host that refuses a mode.
R=$(mktemp -d); trap 'rm -rf "$R"' EXIT
mkdir -p $R/bin $R/tmp $R/v $R/ck
sed -e "s#/tmp/#$R/tmp/#g" -e "s#/usrdata/opt/var/edidtool#$R/bin/edidtool#" -e "s#/usrdata/opt/var/log/dp-edid.log#$R/log#" \
    -e "s#/sys/kernel/debug/clk/cgu_dp_vid_clk/clk_enable_count#$R/ck/n#" -e "s#^V=.*#V=$R/v#" \
    -e "s#/usrdata/opt/bin/dp-fps.sh#$R/bin/fps#" -e "s#/proc/uptime#$R/up#g" "${1:-device/opt/bin/dp-edid.sh}" > $R/s.sh
echo "1 1" > $R/up; echo 9 > $R/id; echo 1 > $R/ck/n; echo on > $R/tmp/dp.mode
cat > $R/bin/edidtool <<X
#!/bin/sh
[ "\$1" = get ] && { cat $R/id; exit; }
echo "\$2" > $R/id; echo "\$2" >> $R/sets; [ "\$2" = 3 ] && echo 0 > $R/ck/n || echo 1 > $R/ck/n
X
printf '#!/bin/sh\necho 60\n' > $R/bin/fps
printf '#!/bin/sh\n[ "$1" = dpgdc ]\n' > $R/bin/pidof
printf '#!/bin/sh\nsleep 0.0$(($1 / 100000))\n' > $R/bin/usleep
printf '#!/bin/sh\nexit 0\n' | tee $R/bin/mount $R/bin/umount > $R/bin/mountpoint
printf '#!/bin/sh\n[ "$1" = -n ] && exec perl -e '"'"'open(F,">&=9");exit(flock(F,6)?0:1)'"'"'\nexec perl -e '"'"'open(F,">&=9");flock(F,2)'"'"'\n' > $R/bin/flock
chmod +x $R/bin/*; export PATH=$R/bin:$PATH
fail() { echo "FAIL: $*"; cat $R/log $R/sets; exit 1; }
sh $R/s.sh 4 & sleep 0.1; sh $R/s.sh 1 & sleep 0.03; sh $R/s.sh 5 & wait
[ "$(cat $R/id)" = 5 ] || fail "the newest press lost: $(cat $R/id)"
[ "$(cat $R/tmp/dp.mode)" = on ] || fail "dp.mode"
: > $R/sets; sh $R/s.sh 3 & sleep 0.2; sh $R/s.sh 3 & wait
[ "$(cat $R/id)" = 9 ] || fail "no fallback"
[ "$(grep -c 3 $R/sets)" = 1 ] || fail "a refused mode was tried again"
sh $R/s.sh 4 & sleep 0.1; echo off > $R/tmp/n; mv $R/tmp/n $R/tmp/dp.mode; wait       # left DP meanwhile
[ "$(cat $R/tmp/dp.mode)" = off ] || fail "DP switched on over the menu"
echo "dp_edid: ok"
