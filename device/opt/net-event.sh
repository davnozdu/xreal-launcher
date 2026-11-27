#!/bin/sh
# net-event.sh - mdev hook for USB network interfaces.
#
# mdev runs us straight from the kernel's uevent handler, so we must not do any
# work here: just kick one reconciliation pass in the background and return.
# Rule in /etc/mdev.conf:
#   usb[01]  0:0 660 * /usrdata/opt/net-event.sh
( /usrdata/opt/net.sh --once >/dev/null 2>&1 & )
exit 0
