#!/bin/sh
# logtrim.sh - keep the glasses' own logs small and readable.
# Runs once per boot from /etc/init.d/swapfile.sh (sysinit, before any daemon has
# the logs open). Power cuts (unplugging the cable) leave runs of NUL bytes in
# files that were being appended to: net.log had grown to 110k "empty lines" and
# boot.log to 2 MB. A log over MAX bytes, or with NULs in it, is rewritten without
# the NULs and cut to its last KEEP lines.
[ -x /usrdata/opt/bin/debug-logs.sh ] && /usrdata/opt/bin/debug-logs.sh early   # vendor's logs to RAM
MAX=262144
KEEP=1000
has_nul() { [ -n "$(tr -dc '\000' < "$1" | head -c 1)" ]; }
for f in /usrdata/opt/var/log/*.log /usrdata/kmods/boot.log; do
	[ -s "$f" ] || continue
	if [ "$(wc -c < "$f")" -gt "$MAX" ] || has_nul "$f"; then
		tr -d '\000' < "$f" | tail -n $KEEP > "$f.trim" && mv -f "$f.trim" "$f"
	fi
done
sync
