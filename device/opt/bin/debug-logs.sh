#!/bin/sh
# debug-logs.sh on | off | apply | early | status
#
# One switch for the logs of everything on the glasses (Settings -> System -> Debug Logs).
#   OFF (default)  no log is written at all, neither to the internal storage nor to RAM.
#   ON             logs are written, but to RAM (/tmp, var/log): they are gone after a
#                  power-off, and the internal storage, which wears out, is left alone.
# The programs know nothing about it: while the switch is off, the path of a log is a link to
# /dev/null. A program that keeps its log open follows at the next start of the glasses.
# rc.unslung runs `apply` at every boot, the launcher after the row is switched; logtrim.sh runs
# `early` before the vendor's services start.
OPT=${OPT:-/usrdata/opt}
USR=${USR:-/usrdata}
TMP=${TMP_DIR:-/tmp}
CORE=${CORE:-/proc/sys/kernel/core_pattern}
PILOT_OFF=${PILOT_OFF:-/etc/services/pilot/down}
FLAG=$OPT/var/debug-logs

# <where a program writes> <name in /tmp>: logs that used to go to the internal storage
FLASH="$OPT/var/htd.log htd.log
$OPT/var/als_stream.log als_stream.log
$OPT/var/player.log player.log
$USR/iptv/iptv.log iptv.log
$USR/xtorr/portal-worker.log xtorr-worker.log
$USR/kmods/boot.log kmods-boot.log
$USR/audio/audio_service.log audio_service.log
$USR/audio/UVC_AUDIO_Ai.log UVC_AUDIO_Ai.log
$USR/audio/UVC_AUDIO_Ai_DP_Monitor.log UVC_AUDIO_Ai_DP_Monitor.log
$USR/audio/UVC_AUDIO_Ai_send.log UVC_AUDIO_Ai_send.log
$USR/audio/UVC_AUDIO_Ao.log UVC_AUDIO_Ao.log
$USR/audio/UVC_AUDIO_Ao_send.log UVC_AUDIO_Ao_send.log
$USR/audio/mic_callback.log mic_callback.log"

# Not here, because a program reads them back: xreal-yt-bridge.log (YouTube takes the address
# of its server from it), xrealmouse.log (AirMouse shows the reason of a failure).
LOGS="htd.log als_stream.log player.log iptv.log xtorr-worker.log kmods-boot.log
audio_service.log UVC_AUDIO_Ai.log UVC_AUDIO_Ai_DP_Monitor.log UVC_AUDIO_Ai_send.log
UVC_AUDIO_Ao.log UVC_AUDIO_Ao_send.log mic_callback.log
boot.log posed.log pose-shadow.log sixd.log sensors-follow.log xbulk.log xtorr-portal.log
xreal_filemanager.log xreal_fm_player.log xrealdict.log xreal-fb.log xreal-tg.log
xreal-plex/plex.log xreal-plex/player.log"
VARLOGS="audio-on.log boot-guard.log boot.log cpufreq.log dp-edid.log dpgdc.log early-telnet.log
fpsguard.log launcher-exit.log net.log portal.log s47.log scan.log temp.tsv timesync.log
trigger.log xreal-audiod.log"

# link TARGET PATH: touches the storage only when the link is not there yet
link() {
    [ "$(readlink "$2" 2>/dev/null)" = "$1" ] && return
    ln -sf "$1" "$2"
}

# What has to happen before the vendor's services write.
early() {
    # Reading a file or passing a byte through a pipe must not write its time to the flash.
    [ "$USR" = /usrdata ] && { mount -o remount,noatime,lazytime /usrdata; mount -o remount,noatime /; }
    # The vendor copies the log of the USB controller (~30 KB) and the traces of a crash to
    # /usrdata/log at every boot. That is a link to a small folder in RAM: log_createpath.sh runs
    # before this script, does not find the folder and writes nothing; it is made here.
    # Only where Pilot does not run: it keeps a log of its own there and was never tried with 2 MB.
    V=$TMP/vendor-log
    if [ ! -e "$PILOT_OFF" ]; then
        if [ -L "$USR/log" ]; then                          # Pilot was switched on again
            rm -f "$USR/log"; mkdir -p "$USR/log/log_00"; ln -s "$USR/log/log_00" "$USR/log/current_log_dir"
        fi
        return
    fi
    if [ ! -L "$USR/log" ]; then
        if [ -d "$USR/log" ]; then
            mkdir -p "$USR/log.old" && mv "$USR/log" "$USR/log.old/$(date +%s)" || return
        fi
        ln -s "$V" "$USR/log"
    fi
    if [ ! -d "$V" ]; then
        mkdir -p "$V"
        [ "$USR" = /usrdata ] && mount -t tmpfs -o size=2m,mode=755 vendor-log "$V"
    fi
    [ -e "$V/current_log_dir" ] || { mkdir -p "$V/log_00"; ln -sf "$USR/log/log_00" "$V/current_log_dir"; }
}

apply() {
    early
    echo "$FLASH" | while read -r path name; do
        [ -d "${path%/*}" ] || continue                     # the app is not installed
        [ -f "$path" ] && [ ! -L "$path" ] && mv -f "$path" "$path.old"
        link "$TMP/$name" "$path"
    done
    mkdir -p "$TMP/xreal-plex"
    for f in $(for n in $LOGS; do echo "$TMP/$n"; done; for n in $VARLOGS; do echo "$OPT/var/log/$n"; done); do
        if [ -e "$FLAG" ]; then
            [ -L "$f" ] && rm -f "$f"
        elif [ ! -L "$f" ]; then
            [ -f "$f" ] && : > "$f"                         # give the RAM back even if it is open
            link /dev/null "$f"
        fi
    done
    # A crash writes the whole memory of the program to the internal storage. A folder that does
    # not exist = no dump. (Never /dev/null here: the kernel deletes the file before it writes.)
    [ -w "$CORE" ] || return 0
    if [ -e "$FLAG" ]; then echo "/usrdata/log/current_log_dir/core.%e.%p" > "$CORE"
    else echo "/nonexistent/core" > "$CORE"; fi
}

case "$1" in
on) : > "$FLAG"; apply ;;
off) rm -f "$FLAG"; apply ;;
apply) apply ;;
early) early ;;
status) [ -e "$FLAG" ] && echo on || echo off ;;
*) echo "usage: debug-logs.sh on|off|apply|early|status"; exit 1 ;;
esac
