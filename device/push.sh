#!/bin/sh
# push.sh - copy device/ to the glasses and run install.sh there.
#
# Runs on the Mac. The glasses are reachable in two ways:
#   * cable into the Mac          -> root@169.254.1.1:22
#   * cable into the phone, with the DNAT rule on the phone
#                                -> root@<phone-wifi-ip>:2222
#
#   ./device/push.sh                                    # cable into the Mac
#   ./device/push.sh -h root@172.16.1.246 -p 2222       # through the phone
#   ./device/push.sh --launcher dist/xreal_launcher     # with a CI artifact

set -e
HERE=$(cd "$(dirname "$0")" && pwd)

HOST=root@169.254.1.1
PORT=22
LAUNCHER=""
KEY=${XREAL_KEY:-$HOME/.ssh/xreal_onepro_rsa}
STAGE=/tmp/xl-deploy

usage() {
    sed -n '2,12p' "$0"
    exit 1
}

while [ $# -gt 0 ]; do
    case "$1" in
        -h|--host) HOST=$2; shift 2 ;;
        -p|--port) PORT=$2; shift 2 ;;
        -k|--key) KEY=$2; shift 2 ;;
        --launcher) LAUNCHER=$2; shift 2 ;;
        *) usage ;;
    esac
done

SSH="ssh -p $PORT -i $KEY -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa -o StrictHostKeyChecking=no"
SCP="scp -O -P $PORT -i $KEY -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa -o StrictHostKeyChecking=no"

echo "push: $HERE -> $HOST:$STAGE"
$SSH "$HOST" "rm -rf $STAGE && mkdir -p $STAGE"
tar czf - -C "$HERE" . | $SSH "$HOST" "tar xzf - -C $STAGE"

ARGS=""
if [ -n "$LAUNCHER" ]; then
    [ -f "$LAUNCHER" ] || { echo "push: $LAUNCHER not found"; exit 1; }
    $SCP "$LAUNCHER" "$HOST:$STAGE/xreal_launcher"
    ARGS="--launcher $STAGE/xreal_launcher"
fi

$SSH "$HOST" "sh $STAGE/install.sh $ARGS"
