#!/bin/sh
# reboot glasses Pilot-free and start dpgdc
G=/private/tmp/claude-501/s/561652574056/scratchpad/g.sh
$G 'rm -f /tmp/gdc_h; touch /etc/services/pilot/down; sync; (setsid /usrdata/opt/xreboot.sh >/dev/null 2>&1 &); echo rb'
sleep 6
for i in $(seq 1 80); do U=$($G 'cut -d. -f1 /proc/uptime' 2>/dev/null); [ -n "$U" ] && [ "$U" -lt 100 ] && break; sleep 1; done
$G "rm -f /etc/services/pilot/down; sync; cd /tmp; ($* OWNER=1 CBMODE=1 CBEV1=1 HOLD=3 TMO=500 SECS=3600 /usrdata/opt/var/dpgdc > /usrdata/opt/var/dpgdc.log 2>&1 &); rm -f /dev/shm/xreal_pose; (LIVE=1 POSED=1 /usrdata/opt/phost/phost 0 1 > /tmp/posed.log 2>&1 &); sleep 7; grep -E '^(EC|NRDisplaySetPipe|t=)' /usrdata/opt/var/dpgdc.log"
