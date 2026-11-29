#!/bin/sh
# glasses.sh - одна точка входа к очкам вместо длинных ssh-команд.
#
#   ./glass.sh sh                 интерактивная оболочка на очках
#   ./glass.sh run '<cmd>'        выполнить команду
#   ./glass.sh push <файлы...>    быстрая отгрузка (tar по одному ssh-каналу)
#   ./glass.sh pull <путь> [куда] забрать файл/каталог
#   ./glass.sh status             память, диск, процессы, сеть
#   ./glass.sh logs [launcher|player]
#   ./glass.sh video <файл> [сек] проиграть ролик в очках
#   ./glass.sh snip <portal|menu|keyboard>  снять экран в BMP и забрать на Mac
#
# Пароль берётся из окружения XREAL_PASS, иначе спрашивается один раз
# и кэшируется в ~/.xreal_pass (права 600).
set -e

HOST=${XREAL_HOST:-169.254.1.1}
OPTS="-o ConnectTimeout=10 -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa
      -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR
      -o PubkeyAuthentication=no -o PreferredAuthentications=password"

pass_file="$HOME/.xreal_pass"
if [ -n "$XREAL_PASS" ]; then
    PASS=$XREAL_PASS
elif [ -f "$pass_file" ]; then
    PASS=$(cat "$pass_file")
else
    printf 'пароль root на очках: ' >&2
    stty -echo; read -r PASS; stty echo; echo >&2
    umask 077; printf '%s' "$PASS" > "$pass_file"
fi
export SSHPASS=$PASS

rsh() { sshpass -e ssh $OPTS "root@$HOST" "$@"; }
rcp() { sshpass -e scp -O $OPTS "$@"; }

cmd=${1:-status}
shift 2>/dev/null || true

case "$cmd" in
sh)   exec sshpass -e ssh $OPTS "root@$HOST" ;;
run)  rsh "$1" ;;
push)
    # tar по одному соединению: на порядок быстрее, чем пофайловый scp
    [ $# -gt 0 ] || { echo "usage: glass.sh push <files...>" >&2; exit 2; }
    tar -C / -czf - "$@" 2>/dev/null | rsh 'mkdir -p /usrdata/upload && tar -C /usrdata/upload -xzf -'
    ;;
pull)
    src=$1; dst=${2:-.}
    rsh "tar -C / -czf - '$src' 2>/dev/null" | tar -C "$dst" -xzf -
    ;;
status)
    rsh 'echo "--- память ---"; free | head -3
         echo "--- диск ---"; df -h /usrdata / | tail -3
         echo "--- процессы ---"; ps w | grep -E "[p]ilot|[x]real_launcher|[x]real_miniplay|[x]realmouse" | awk "{print \$1, \$5}"
         echo "--- сеть ---"; ifconfig 2>/dev/null | grep -A1 "inet " | head -6
         echo "--- декодер ---"; ls /dev | grep -E "vdec|mpp" | tr "\n" " "; echo'
    ;;
logs)
    case "${1:-launcher}" in
        player) rsh 'tail -40 /usrdata/opt/var/player.log 2>/dev/null || echo "нет player.log"' ;;
        *)      rsh 'tail -40 /usrdata/opt/var/log/launcher.log' ;;
    esac
    ;;
video)
    f=$1; t=${2:-30}
    rcp "$f" "root@$HOST:/usrdata/test.mp4" >/dev/null
    rsh "cd /usrdata/opt/packages/player && (nohup ./xreal_miniplay --hwdecode /usrdata/test.mp4 $t > /usrdata/opt/var/player.log 2>&1 &); sleep 2; grep -E 'decoder ready|Playing' /usrdata/opt/var/player.log | tail -2"
    ;;
snip)
    what=${1:-portal}
    rsh "/usrdata/opt/bin/xreal_launcher --shot $what /usrdata/opt/var/shot.bmp >/dev/null 2>&1"
    rcp "root@$HOST:/usrdata/opt/var/shot.bmp" "./shot.bmp" >/dev/null
    sips -s format png shot.bmp --out "shot-$what.png" >/dev/null 2>&1 || true
    echo "shot-$what.png"
    ;;
*)
    sed -n '2,18p' "$0"
    ;;
esac
