#!/bin/sh
# boot-ready.sh EXTRA_S - lazy start for secondary services.
# Waits until the USB host finished the handshake (UDC "configured"; instant on a laptop,
# several seconds on a phone OTG port), then EXTRA_S more seconds. Without a data host
# (power bank) it gives up waiting for the handshake after 90 s of uptime.
extra=${1:-0}
up() { cut -d. -f1 /proc/uptime; }
while [ "$(cat /sys/class/udc/*/state 2>/dev/null | head -1)" != "configured" ] && [ "$(up)" -lt 90 ]; do sleep 1; done
t=$(up)
[ -e /tmp/xreal.usb_ready ] || echo "$t" > /tmp/xreal.usb_ready
sleep "$extra"
