#!/bin/sh
# Restore the boot-time "sensors off" in /usrdata/run.sh (clean IMU FIFO for pilot),
# drop the stale comments left by the previous edit, keep the 25 s call commented and
# the sensors-follow watchdog line. Idempotent.
R=/usrdata/run.sh
if grep -q "^\[ -x \$OPT/bin/sensors.sh \] && \$OPT/bin/sensors.sh off$" "$R"; then
    echo "already restored"
    sed -n '38,48p' "$R"
    exit 0
fi
LN=$(grep -n "keep off-call disabled" "$R" | cut -d: -f1)
if [ -z "$LN" ]; then
    echo "anchor line not found" >&2
    sed -n '35,50p' "$R" >&2
    exit 1
fi
awk -v ln="$LN" '
NR==ln {
  print "[ -x $OPT/bin/sensors.sh ] && $OPT/bin/sensors.sh off"
  print "# Boot state: sensors off so Pilot meets a clean IMU FIFO; Pilot enables them itself at start."
  print "# The old \"sensors.sh off\" 25 s after boot is gone: it killed 3DoF head tracking"
  print "# (dmesg: WARNING __free_irq, Comm: sensors.sh). Mode switching is sensors-follow.sh."
  next
}
/^# Pilot enables the IMU when it starts/ { next }
/^# the boot has settled, otherwise the sensors/ { next }
{ print }
' "$R" > /tmp/run.sh.n
sh -n /tmp/run.sh.n || { echo "syntax check failed" >&2; exit 1; }
cp /tmp/run.sh.n "$R"
chmod 755 "$R"
sync
echo "restored:"
sed -n '38,48p' "$R"
