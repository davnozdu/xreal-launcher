#!/bin/sh
# install.sh - deploy the launcher, the player and the helper scripts to the glasses.
#
# Runs ON the device. Normally started by install-mac.sh / install-linux.sh /
# install-windows.ps1, which download the release binaries and copy this tree over.
#
#   sh install.sh --launcher /tmp/xreal_launcher --player /tmp/xreal_miniplay
#   sh install.sh --launcher /tmp/xreal_launcher --no-player
#   sh install.sh --no-restart
#
# Idempotent: re-running refreshes the files, keeps an existing
# /usrdata/xreal_launcher.conf and restarts the services.

B=/usrdata/opt
HERE=$(cd "$(dirname "$0")" && pwd)
LAUNCHER=""
PLAYER=""
AUDQ=""
FPSGUARD=""
VBTOOL=""
NO_PLAYER=0
RESTART=1
say() { echo "install: $*"; }

# logs stay small and no dead ones: the glasses lose power when unplugged, so
# anything unwritten is lost anyway - keeping them short is the point
trim_log() {   # trim_log <file> [keep-lines]
    [ -f "$1" ] || return 0
    size=$(wc -c < "$1" 2>/dev/null || echo 0)
    [ "$size" -gt 32768 ] || return 0
    keep=${2:-200}
    tail -n "$keep" "$1" > "$1.tmp" && mv -f "$1.tmp" "$1"
}

while [ $# -gt 0 ]; do
    case "$1" in
        --launcher) LAUNCHER=$2; shift 2 ;;
        --player) PLAYER=$2; shift 2 ;;
        --mouse) MOUSE=$2; shift 2 ;;
        --fpsguard) FPSGUARD=$2; shift 2 ;;
        --audq) AUDQ=$2; shift 2 ;;
        --vbtool) VBTOOL=$2; shift 2 ;;
        --no-player) NO_PLAYER=1; shift ;;
        --no-restart) RESTART=0; shift ;;
        *) shift ;;
    esac
done

[ -d "$HERE/opt" ] || { echo "install: $HERE/opt not found"; exit 1; }

mkdir -p "$B/bin" "$B/lib" "$B/init.d" "$B/packages" "$B/apps" "$B/var/log"

for f in net.sh udhcpc.script net-event.sh timesync.sh; do
    cp -f "$HERE/opt/$f" "$B/$f" && chmod +x "$B/$f" || exit 1
done
# menu entries and the launcher call these from /usrdata/opt/bin
for f in airmouse.sh sensors.sh sensors-follow.sh portal-sync.sh portal-browser.sh portal-demo.sh kb-ask.sh pilot-off.sh cloud-open.sh dp-edid.sh dp-fps.sh boot-guard.sh early-telnet.sh debug-logs.sh; do
    cp -f "$HERE/opt/bin/$f" "$B/bin/$f" && chmod +x "$B/bin/$f" || exit 1
done
cp -f "$HERE/opt/lib/scan_apps.sh" "$B/lib/scan_apps.sh" && chmod +x "$B/lib/scan_apps.sh"
cp -f "$HERE/opt/init.d/S45-net" "$B/init.d/S45-net" && chmod +x "$B/init.d/S45-net"
cp -f "$HERE/opt/init.d/S46-timesync" "$B/init.d/S46-timesync" && chmod +x "$B/init.d/S46-timesync"
cp -f "$HERE/opt/init.d/S50-launcher" "$B/init.d/S50-launcher" && chmod +x "$B/init.d/S50-launcher"
cp -f "$HERE/opt/init.d/S47-dp" "$B/init.d/S47-dp" && chmod +x "$B/init.d/S47-dp"
# boot guard: counts boots that never came up, drops to the plain boot EDID after two,
# and puts telnetd on 2223 as early as userland allows (see docs/boot-recovery.md)
cp -f "$HERE/opt/init.d/S41-boot-guard" "$B/init.d/S41-boot-guard" && chmod +x "$B/init.d/S41-boot-guard"
# one choke point for dprx_video_attrs/fps: a stopped video clock makes that read hang the SoC
cp -f "$HERE/opt/init.d/S42-dp-fpsguard" "$B/init.d/S42-dp-fpsguard" && chmod +x "$B/init.d/S42-dp-fpsguard"
if ! grep -q 'early-telnet' /usrdata/run.sh 2>/dev/null; then
    sed -i '1a # rescue: telnetd before anything that can hang the DP path\n[ -x /usrdata/opt/bin/early-telnet.sh ] && /usrdata/opt/bin/early-telnet.sh 2>/dev/null' /usrdata/run.sh 2>/dev/null \
        && say "early telnetd hook added to /usrdata/run.sh"
fi
# звук для режима обычной USB-гарнитуры: усилитель очков сам не включается
cp -f "$HERE/opt/audiod.sh" "$B/audiod.sh" && chmod +x "$B/audiod.sh" || exit 1
cp -f "$HERE/opt/audio_on.sh" "$B/audio_on.sh" && chmod +x "$B/audio_on.sh" || exit 1
cp -f "$HERE/opt/init.d/S60-audio-on" "$B/init.d/S60-audio-on" && chmod +x "$B/init.d/S60-audio-on"
# CPU clock follows the load instead of a fixed 1272 MHz
cp -f "$HERE/opt/cpufreqd.sh" "$B/cpufreqd.sh" && chmod +x "$B/cpufreqd.sh" || exit 1
cp -f "$HERE/opt/init.d/S55-cpufreq" "$B/init.d/S55-cpufreq" && chmod +x "$B/init.d/S55-cpufreq"
# plain 2D DP measured smooth at 504 MHz (see the header of cpufreqd.sh); Pilot
# lifts the ceiling itself for AI HDR / 2D->3D. Keep a hand-edited conf.
if [ ! -f "$B/cpufreq.conf" ]; then
    echo "dp_max=504000" > "$B/cpufreq.conf" && say "cpufreq.conf: dp_max=504000"
fi
if [ -n "$AUDQ" ] && [ -f "$AUDQ" ]; then
    cp -f "$AUDQ" "$B/bin/audq" && chmod +x "$B/bin/audq" && say "audq installed"
elif [ -x "$B/bin/audq" ]; then
    say "audq kept from the previous install"
else
    say "NOTE: no audq binary (--audq) — звук в режиме гарнитуры сам не включится"
fi

if [ -n "$FPSGUARD" ] && [ -f "$FPSGUARD" ]; then
    cp -f "$FPSGUARD" "$B/bin/xreal_fpsguard.new" && chmod +x "$B/bin/xreal_fpsguard.new" || exit 1
    [ -f "$B/bin/xreal_fpsguard" ] && killall -q -9 xreal_fpsguard 2>/dev/null
    mv -f "$B/bin/xreal_fpsguard.new" "$B/bin/xreal_fpsguard" && say "xreal_fpsguard installed"
elif [ -x "$B/bin/xreal_fpsguard" ]; then
    say "xreal_fpsguard kept from the previous install"
else
    say "NOTE: no xreal_fpsguard binary (--fpsguard) — fps reads stay unguarded"
fi

# 1080p from the phone: pilot-off.sh unloads Pilot and vbtool frees its MMZ pools
if [ -n "$VBTOOL" ] && [ -f "$VBTOOL" ]; then
    cp -f "$VBTOOL" "$B/bin/vbtool" && chmod +x "$B/bin/vbtool" && say "vbtool installed"
elif [ ! -x "$B/bin/vbtool" ]; then
    say "NOTE: no vbtool binary (--vbtool) — 1080p с телефона не поместится в память"
fi

# пункты меню из пакета (AirMouse и т.п.)
if [ -d "$HERE/opt/apps" ]; then
    for f in "$HERE"/opt/apps/*; do
        [ -f "$f" ] || continue
        cp -f "$f" "$B/apps/$(basename "$f")" && chmod +x "$B/apps/$(basename "$f")" || exit 1
    done
fi

mkdir -p "$B/packages/netstatus" "$B/packages/airmouse" "$B/packages/portal"
cp -f "$HERE/opt/packages/netstatus/app.conf" "$B/packages/netstatus/app.conf"
cp -f "$HERE/opt/packages/airmouse/app.conf" "$B/packages/airmouse/app.conf"
cp -f "$HERE/opt/packages/portal/app.conf" "$B/packages/portal/app.conf"

# каталог портала: демо-карточки только при первой установке
mkdir -p "$B/var/portal/img"
if [ ! -f "$B/var/portal/cards.tsv" ] && [ -f "$HERE/opt/var/portal/cards.tsv" ]; then
    cp -f "$HERE/opt/var/portal/cards.tsv" "$B/var/portal/cards.tsv" && say "portal cards installed"
fi

# AirMouse conf: only on first install, tuned values stay
if [ ! -f "$B/var/airmouse.conf" ] && [ -f "$HERE/opt/var/airmouse.conf" ]; then
    cp -f "$HERE/opt/var/airmouse.conf" "$B/var/airmouse.conf" && say "airmouse.conf installed"
fi

# config only on first install: never overwrite what the user tuned
if [ ! -f /usrdata/xreal_launcher.conf ]; then
    cp -f "$HERE/etc/xreal_launcher.conf" /usrdata/xreal_launcher.conf && say "config installed"
fi

# keytrigger.sh counted the same clicks, so it must stay disabled
if [ -f "$B/init.d/S50-keytrigger" ]; then
    mv -f "$B/init.d/S50-keytrigger" "$B/init.d/S50-keytrigger.off" && say "keytrigger.sh disabled"
fi

# binaries come from CI releases; rename into place because the old inode may be busy
if [ -n "$LAUNCHER" ]; then
    cp -f "$LAUNCHER" "$B/bin/xreal_launcher.new" && chmod +x "$B/bin/xreal_launcher.new" || exit 1
    mv -f "$B/bin/xreal_launcher.new" "$B/bin/xreal_launcher" && say "launcher installed"
fi

if [ -n "$MOUSE" ]; then
    cp -f "$MOUSE" "$B/bin/xrealmouse.new" && chmod +x "$B/bin/xrealmouse.new" || exit 1
    mv -f "$B/bin/xrealmouse.new" "$B/bin/xrealmouse" && say "xrealmouse installed"
fi

# SNTP helper for the clock service
TIMESYNC=$(ls "$HERE/xreal_timesync" "$HERE/../xreal_timesync" "$HERE/../dist/xreal_timesync" 2>/dev/null | head -1)
if [ -n "$TIMESYNC" ]; then
    cp -f "$TIMESYNC" "$B/bin/xreal_timesync.new" && chmod +x "$B/bin/xreal_timesync.new" &&
        mv -f "$B/bin/xreal_timesync.new" "$B/bin/xreal_timesync" && say "xreal_timesync installed"
fi

# console tools (busybox has vi): nano, mc/mcedit, with their own terminfo, in $B/tools;
# small wrappers in /usrdata/bin (already on root's PATH) set TERMINFO/TERM
TOOLS=$(ls "$HERE/xreal-console-tools.tar.gz" "$HERE/../xreal-console-tools.tar.gz" \
             "$HERE/../dist/xreal-console-tools.tar.gz" 2>/dev/null | head -1)
if [ -n "$TOOLS" ]; then
    rm -rf "$B/tools.new" && mkdir -p "$B/tools.new" &&
        tar xzf "$TOOLS" -C "$B/tools.new" && [ -x "$B/tools.new/tools/bin/nano" ] &&
        rm -rf "$B/tools" && mv "$B/tools.new/tools" "$B/tools" && rmdir "$B/tools.new" && {
        mkdir -p /usrdata/bin
        for t in nano mc mcedit mcview; do
            printf '#!/bin/sh\nexport TERMINFO=%s/tools/share/terminfo\n[ -n "$TERM" ] && [ "$TERM" != dumb ] || export TERM=xterm-256color\nexec %s/tools/bin/%s "$@"\n' \
                "$B" "$B" "$t" > "/usrdata/bin/$t" && chmod +x "/usrdata/bin/$t"
        done
        say "console tools installed (nano, mc, mcedit)"
    } || { rm -rf "$B/tools.new"; say "console tools: unpack failed, skipped"; }
fi

if [ "$NO_PLAYER" = 1 ]; then
    if [ -d "$B/packages/player" ]; then
        rm -rf "$B/packages/player" && say "player removed"
    fi
elif [ -n "$PLAYER" ]; then
    mkdir -p "$B/packages/player"
    cp -f "$PLAYER" "$B/packages/player/xreal_miniplay.new" && chmod +x "$B/packages/player/xreal_miniplay.new" || exit 1
    mv -f "$B/packages/player/xreal_miniplay.new" "$B/packages/player/xreal_miniplay"
    cp -f "$HERE/opt/packages/player/app.conf" "$B/packages/player/app.conf"
    say "player installed"
fi

# mdev hook: react to the cable going in instead of polling for it
while read -r line; do
    case "$line" in ""|\#*) continue ;; esac
    hook=$(echo "$line" | awk '{print $NF}')
    if grep -qF "$hook" /etc/mdev.conf 2>/dev/null; then
        say "mdev rule for $hook already present"
    else
        echo "$line" >> /etc/mdev.conf && say "mdev rule for $hook added"
    fi
done < "$HERE/etc/mdev.conf.append"

"$B/lib/scan_apps.sh" >/dev/null 2>&1 && say "app list rebuilt"

# the glasses are powered from the USB port: without sync an unplug can leave
# freshly written files empty (ext4 lost the last writes)
rm -f "$B/var/log/trigger.log"
trim_log "$B/var/log/net.log" 200
trim_log "$B/var/log/launcher.log" 300
trim_log "$B/var/log/scan.log" 200
trim_log "$B/var/log/boot.log" 200
sync && say "synced"

if [ "$RESTART" = 1 ]; then
    for d in /proc/[0-9]*; do
        p=${d#/proc/}
        c=$(tr '\0' ' ' < "$d/cmdline" 2>/dev/null)
        case "$c" in
            *"$B/net.sh"*|*"$B/timesync.sh"*|*"$B/bin/xreal_launcher"*) kill "$p" 2>/dev/null ;;
        esac
    done
    sleep 1
    rm -f /tmp/net.pid
    "$B/bin/optctl" start S45-net >/dev/null 2>&1
    "$B/bin/optctl" start S46-timesync >/dev/null 2>&1
    "$B/bin/optctl" start S50-launcher >/dev/null 2>&1
    "$B/bin/optctl" start S60-audio-on >/dev/null 2>&1
    say "services restarted"
fi

[ -x "$B/bin/xreal_launcher" ] || say "NOTE: no launcher binary (pass --launcher, or download a release)"

say "done"
"$B/net.sh" --status
