#!/bin/sh
# early-telnet.sh - start a root telnetd as early as userland allows, so the glasses can
# be reached even when the DP/EDID path dies a second later. runit starts its own telnetd
# later (same port); whichever starts first owns the port, the other one is harmless.
LOG=/usrdata/opt/var/log/early-telnet.log
up=$(cut -d' ' -f1 /proc/uptime)
[ -n "$(pidof telnetd)" ] && { echo "$up telnetd already up" >> "$LOG"; exit 0; }
/usr/sbin/telnetd -b 0.0.0.0 -p 2223 -F >/dev/null 2>&1 &
sleep 0.2
echo "$up early telnetd pid=$(pidof telnetd)" >> "$LOG"
