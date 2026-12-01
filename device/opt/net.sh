#!/bin/sh
# net.sh - internet for the glasses through whatever host the USB cable is in.
#
# Two ways to get an upstream, tried in this order:
#
#   tether  the phone shares its internet over USB. The phone runs a DHCP server
#           on that link, so the glasses just take a lease with udhcpc: address,
#           gateway and DNS come from the phone and its tethering does the NAT.
#           Nothing to set up on the phone.
#   host    a PC that does not serve DHCP (macOS with pf NAT). The glasses run
#           their own dhcpd on usb0/usb1 (see /etc/dhcpd.conf) and the host takes
#           169.254.1.10 from it; that lease is in /tmp/dhcpd.lease, so the
#           gateway can be discovered and used as the default route.
#
#   net.sh            keeper loop (started by init.d/S45-net)
#   net.sh --status   short report, used by the launcher's NETWORK page

LOG=/usrdata/opt/var/log/net.log
PIDFILE=/tmp/net.pid
TETHER=/tmp/tether.state
LEASE=/tmp/dhcpd.lease
UDBUDGET_DEV=usb0
PCDEV=usb1
PCSUBNET=169.254.1.
PCFALLBACK=169.254.1.10
PROBE=1.1.1.1

log() {
    printf '%s %s\n' "$(/bin/date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$LOG"
}

tether_router() {
    [ -r "$TETHER" ] || return 1
    sed -n 's/^ROUTER=//p' "$TETHER"
}

tether_ip() {
    [ -r "$TETHER" ] || return 1
    sed -n 's/^IP=//p' "$TETHER"
}

have_tether() {
    r=$(tether_router) || return 1
    [ -n "$r" ]
}

try_tether() {
    [ -d "/sys/class/net/$UDBUDGET_DEV" ] || return 1
    /sbin/udhcpc -i "$UDBUDGET_DEV" -s /usrdata/opt/udhcpc.script -f -q -n -t 2 -T 2 \
        >/dev/null 2>&1
    have_tether
}

pc_gateway() {
    ip=$(awk -v pfx="$PCSUBNET" '
        /^lease /            { ip = $2 }
        /binding state active/ { if (index(ip, pfx) == 1) { print ip; exit } }
    ' "$LEASE" 2>/dev/null)
    [ -n "$ip" ] || ip=$PCFALLBACK
    echo "$ip"
}

pc_host_name() {
    awk -v pfx="$PCSUBNET" '
        /^lease /          { ip = $2 }
        /client-hostname/  { if (index(ip, pfx) == 1) { gsub(/[";]/, "", $2); print $2; exit } }
    ' "$LEASE" 2>/dev/null
}

iface_ip() {
    { /sbin/ifconfig "$1" 2>/dev/null || busybox ifconfig "$1" 2>/dev/null; } \
        | awk '/inet addr/ {sub(/.*addr:/, ""); sub(/ .*/, ""); print}'
}

have_default() {
    awk '$2 == "00000000" {found = 1} END {exit !found}' /proc/net/route
}

default_gw() {
    hex=$(awk '$2 == "00000000" {print $3; exit}' /proc/net/route)
    [ -n "$hex" ] || return 1
    echo "$((0x${hex:6:2})).$((0x${hex:4:2})).$((0x${hex:2:2})).$((0x${hex:0:2}))"
}

default_dev() {
    awk '$2 == "00000000" {print $1; exit}' /proc/net/route
}

ensure_route() {   # ensure_route <gateway> <device>
    gw=$1
    dev=$2
    [ -n "$gw" ] || return 1
    if [ "$(default_gw)" = "$gw" ] && [ "$(default_dev)" = "$dev" ]; then
        return 0
    fi
    /sbin/route del default >/dev/null 2>&1
    if /sbin/route add default gw "$gw" "$dev" >/dev/null 2>&1; then
        log "default route -> $gw dev $dev"
        return 0
    fi
    return 1
}

ensure_dns() {
    if [ "$1" != "reset" ] && grep -q '^nameserver' /etc/resolv.conf 2>/dev/null; then return 0; fi
    printf 'nameserver 1.1.1.1\nnameserver 8.8.8.8\n' > /etc/resolv.conf && log "resolv.conf written"
}

icmp_ms() {
    ping -c 1 -W 2 "$1" 2>/dev/null | awk -F'time=' \
        '/time=/ { split($2, a, " "); print a[1]; replied=1; exit } END { if (!replied) exit 1 }'
}

status_report() {
    if have_tether; then
        echo "MODE  tether (phone)"
        echo "IP    $(tether_ip) on $UDBUDGET_DEV"
        echo "GW    $(tether_router)"
    elif [ -d "/sys/class/net/$PCDEV" ]; then
        echo "MODE  host (pc)"
        echo "LINK  $PCDEV $(iface_ip "$PCDEV")"
        echo "GW    $(pc_gateway) $(pc_host_name)"
    else
        echo "MODE  no usb link"
        echo "NET   offline"
        return
    fi
    if have_default; then
        echo "ROUTE default via $(default_gw)"
    else
        echo "ROUTE missing"
    fi
    ms=$(icmp_ms "$PROBE")
    if [ -n "$ms" ]; then echo "NET   $PROBE ok ${ms}ms"; else echo "NET   $PROBE fail"; fi
    if wget -q -O /dev/null -T 5 http://example.com/ 2>/dev/null; then
        echo "HTTP  ok"
    else
        echo "HTTP  fail"
    fi
}

if [ "$1" = "--status" ]; then
    status_report
    exit 0
fi

reconcile() {
    if have_tether; then
        ensure_route "$(tether_router)" "$UDBUDGET_DEV"
        if have_default && icmp_ms "$PROBE" >/dev/null; then return 0; fi
        # The phone can turn sharing off without unplugging the USB cable.
        # Keep a valid lease if only the upstream Internet is unavailable.
        if ping -I "$UDBUDGET_DEV" -c 1 -W 1 "$(tether_router)" >/dev/null 2>&1; then return 1; fi
        rm -f "$TETHER"
        ensure_dns reset
    fi
    if try_tether; then
        ensure_route "$(tether_router)" "$UDBUDGET_DEV"
    elif [ -d "/sys/class/net/$PCDEV" ]; then
        ensure_route "$(pc_gateway)" "$PCDEV"
        ensure_dns
    fi
    have_default && icmp_ms "$PROBE" >/dev/null
}

# The clock: SNTP as soon as there is internet (TLS needs the real date), then every 6 h.
TIMESYNC=/usrdata/opt/bin/xreal_timesync
SYNCED=/tmp/time.synced
sync_time() {
    [ -x "$TIMESYNC" ] || return 0
    [ "$1" = force ] || [ ! -f "$SYNCED" ] || return 0
    if out=$("$TIMESYNC" 2>&1); then
        date +%s > "$SYNCED"
        log "$(echo "$out" | tail -1)"
    else
        log "time sync failed: $(echo "$out" | tail -1)"
    fi
}

# One pass and out: this is what mdev calls when the cable goes in or out, so the
# glasses react to the event instead of polling for it.
if [ "$1" = "--once" ]; then
    if reconcile; then
        log "internet OK via $(default_gw) dev $(default_dev)"
        sync_time
        exit 0
    fi
    log "internet lost"
    exit 1
fi

if [ -f "$PIDFILE" ]; then
    other=$(cat "$PIDFILE" 2>/dev/null)
    if [ -n "$other" ] && [ "$other" != "$$" ] && kill -0 "$other" 2>/dev/null; then
        log "already running as $other, exiting"
        exit 0
    fi
fi
echo $$ > "$PIDFILE"


log "start (pid=$$)"
online=0
while true; do
    if reconcile; then
        [ "$online" = 1 ] || { log "internet OK via $(default_gw) dev $(default_dev)"; online=1; sync_time force; }
        last=$(cat "$SYNCED" 2>/dev/null || echo 0)
        [ $(( $(date +%s) - last )) -gt 21600 ] && sync_time force
    else
        [ "$online" = 1 ] && log "internet lost"
        online=0
    fi
    # Toggling Android's Ethernet tethering does not create a USB add event.
    sleep 15
done
