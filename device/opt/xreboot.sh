#!/bin/sh
# reboot like the launcher: init SIGTERM, then let the SoC watchdog fire
sh /usrdata/opt/bin/boot-guard.sh ok >/dev/null 2>&1   # on purpose, not a crash
sync
kill -TERM 1
sleep 4
echo d > /etc/services/ar_wdt_service/supervise/control 2>/dev/null
echo k > /etc/services/ar_wdt_service/supervise/control 2>/dev/null
for p in $(pidof ar_wdt_service); do kill -9 $p; done
echo heartbeat > /dev/watchdog 2>/dev/null
sleep 30
