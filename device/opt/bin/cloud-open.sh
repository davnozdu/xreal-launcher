#!/bin/sh
# cloud-open.sh <android package> - a portal card of the XREAL Cloud server: opens the
# app on the server's Android and shows it live in the glasses (AirMouse = touch).
# Server and password: /usrdata/opt/var/portal/source.conf
#   CLOUD_SERVER=192.168.0.205
#   CLOUD_PASSWORD=...            (empty when the server has no PASSWORD)
B=/usrdata/opt
P=$B/var/portal
. $P/source.conf 2>/dev/null
LOG=$B/var/log/portal.log
if [ -z "$CLOUD_SERVER" ] || [ -z "$1" ]; then
    echo "cloud-open: CLOUD_SERVER missing in $P/source.conf" >> $LOG
    exit 1
fi
CTL="http://$CLOUD_SERVER:${CLOUD_CONTROL_PORT:-27180}"
VID="http://$CLOUD_SERVER:${CLOUD_VIDEO_PORT:-27191}"
if [ -n "$CLOUD_PASSWORD" ]; then
    CTL="$CTL/p/$CLOUD_PASSWORD"
    AUD="$VID/$CLOUD_PASSWORD/audio"
    VID="$VID/$CLOUD_PASSWORD/live"
else
    AUD="$VID/audio"
    VID="$VID/live"
fi
echo "cloud-open: $1" >> $LOG
# wakes Android if it sleeps (from a snapshot ~10 s) and brings the app to the front
wget -q -T 90 -O /dev/null "$CTL/start?pkg=$1" || echo "cloud-open: start $1 failed" >> $LOG
sh $B/bin/pilot-off.sh >> $LOG 2>&1
export LD_LIBRARY_PATH=/lib:/usr/lib:/usrdata/pilot/bin XREAL_LIVE=1
# sound: Android's audio as its own stream into the continuous output (xreal_audiod);
# CLOUD_AUDIO=aac in source.conf for slow links (PCM needs ~1.5 Mbit/s)
[ "$CLOUD_AUDIO" = aac ] && AUD="$AUD.aac"
AUDIO="--audio-url $AUD"
[ -n "$CLOUD_NO_AUDIO" ] && AUDIO="--no-audio"
exec /usrdata/opt/packages/player/xreal_miniplay $AUDIO "$VID" >> $B/var/log/boot.log 2>&1
