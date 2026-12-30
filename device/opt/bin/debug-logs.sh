#!/bin/sh
# debug-logs.sh on | off | apply | status
#
# One switch for the logs of everything on the glasses (Settings -> System -> Debug Logs).
#   OFF (default)  no log is written at all, neither to the internal storage nor to RAM.
#   ON             logs are written, but to RAM (/tmp, var/log): they are gone after a
#                  power-off, and the internal storage, which wears out, is left alone.
# The programs know nothing about it: while the switch is off, the path of a log is a link to
# /dev/null. A program that keeps its log open follows at the next start of the glasses.
# rc.unslung runs `apply` at every boot, the launcher after the row is switched.
OPT=${OPT:-/usrdata/opt}
USR=${USR:-/usrdata}
TMP=${TMP_DIR:-/tmp}
CORE=${CORE:-/proc/sys/kernel/core_pattern}
FLAG=$OPT/var/debug-logs

# <where a program writes> <name in /tmp>: logs that used to go to the internal storage
FLASH="$OPT/var/htd.log htd.log
$OPT/var/als_stream.log als_stream.log
$OPT/var/player.log player.log
$USR/iptv/iptv.log iptv.log
$USR/xtorr/portal-worker.log xtorr-worker.log
$USR/kmods/boot.log kmods-boot.log"

# Not here, because a program reads them back: xreal-yt-bridge.log (YouTube takes the address
# of its server from it), xrealmouse.log (AirMouse shows the reason of a failure).
LOGS="htd.log als_stream.log player.log iptv.log xtorr-worker.log kmods-boot.log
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

apply() {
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
status) [ -e "$FLAG" ] && echo on || echo off ;;
*) echo "usage: debug-logs.sh on|off|apply|status"; exit 1 ;;
esac
