#!/bin/sh
# install-linux.sh - install the launcher (and the player) on the glasses from Linux.
#
#   ./device/install-linux.sh                                  # glasses in this PC
#   ./device/install-linux.sh -h root@172.16.1.246 -p 2222     # through the phone
#   ./device/install-linux.sh --tag v0.2.0                     # pin a release
#   ./device/install-linux.sh --launcher dist/xreal_launcher   # use a local build
#   ./device/install-linux.sh --no-player                      # launcher only
#
# By default it downloads the newest GitHub releases:
#   davnozdu/xreal-launcher        -> xreal_launcher
#   davnozdu/xreal-one-pro-player  -> xreal_miniplay
# both verified against the SHA256SUMS.txt asset of the same release.
#
# Needs only openssh-client, tar and curl/wget. NetworkManager may show the USB
# link as "Wired connection N" without a route - that is normal, the link is
# link-local and the glasses are the DHCP server on it; we talk to 169.254.1.1.

set -e
HERE=$(cd "$(dirname "$0")" && pwd)

REPO_LAUNCHER=davnozdu/xreal-launcher
REPO_PLAYER=davnozdu/xreal-one-pro-player
ASSET_LAUNCHER=xreal_launcher
ASSET_PLAYER=xreal_miniplay

HOST=root@169.254.1.1
PORT=22
KEY=${XREAL_KEY:-$HOME/.ssh/xreal_onepro_rsa}
LAUNCHER=""
PLAYER=""
NO_PLAYER=0
TAG=""
VERIFY=1
STAGE=/tmp/xl-deploy

say() { echo "install: $*"; }
die() { echo "install: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
    case "$1" in
        -h|--host) HOST=$2; shift 2 ;;
        -p|--port) PORT=$2; shift 2 ;;
        -k|--key) KEY=$2; shift 2 ;;
        --launcher) LAUNCHER=$2; shift 2 ;;
        --player) PLAYER=$2; shift 2 ;;
        --no-player) NO_PLAYER=1; shift ;;
        --tag) TAG=$2; shift 2 ;;
        --no-verify) VERIFY=0; shift ;;
        -*) die "unknown option $1" ;;
        *) HOST=$1; shift ;;
    esac
done

[ -d "$HERE/opt" ] || die "run me from the device/ directory of the repo"
[ -f "$KEY" ] || say "warning - key $KEY not found, ssh may ask for a password"

release_url() {   # release_url <repo> <asset>
    if [ -n "$TAG" ]; then
        echo "https://github.com/$1/releases/download/$TAG/$2"
    else
        echo "https://github.com/$1/releases/latest/download/$2"
    fi
}

fetch() {   # fetch <url> <dest>
    if command -v curl >/dev/null 2>&1; then
        curl -fsSL "$1" -o "$2"
    elif command -v wget >/dev/null 2>&1; then
        wget -q -O "$2" "$1"
    else
        die "curl or wget required"
    fi
}

sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}

grab() {   # grab <repo> <asset> <dest>
    url=$(release_url "$1" "$2")
    say "downloading $url"
    fetch "$url" "$3" || die "download failed - is there a release yet? ($url)"
    [ "$VERIFY" = 1 ] || return 0
    if fetch "$(release_url "$1" SHA256SUMS.txt)" "$3.sums" 2>/dev/null; then
        want=$(awk -v a="$2" '$0 ~ a {print $1; exit}' "$3.sums")
        [ -n "$want" ] || want=$(awk 'NR==1 {print $1}' "$3.sums")
        have=$(sha256_of "$3")
        rm -f "$3.sums"
        [ "$want" = "$have" ] || die "sha256 mismatch for $2 (want $want, got $have)"
        say "sha256 ok for $2"
    else
        say "warning - no SHA256SUMS.txt in the release, skipping the check"
    fi
}

TMP=$(mktemp -d "${TMPDIR:-/tmp}/xl-install.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM

if [ -z "$LAUNCHER" ]; then
    LAUNCHER=$TMP/$ASSET_LAUNCHER
    grab "$REPO_LAUNCHER" "$ASSET_LAUNCHER" "$LAUNCHER"
fi
if [ "$NO_PLAYER" = 0 ] && [ -z "$PLAYER" ]; then
    PLAYER=$TMP/$ASSET_PLAYER
    grab "$REPO_PLAYER" "$ASSET_PLAYER" "$PLAYER" || PLAYER=""
fi

SSH_OPTS="-o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa -o StrictHostKeyChecking=no -o ConnectTimeout=10"
SSH="ssh -p $PORT -i $KEY $SSH_OPTS"

tarball=$TMP/device.tar.gz
tar czf "$tarball" -C "$HERE" .

# the glasses run dropbear, which only speaks the legacy scp protocol; newer
# OpenSSH needs -O for that, older ones do not know the flag at all
copy() {
    scp -O -P "$PORT" -i "$KEY" $SSH_OPTS "$1" "$HOST:$2" 2>/dev/null \
        || scp -P "$PORT" -i "$KEY" $SSH_OPTS "$1" "$HOST:$2"
}

say "deploying to $HOST:$PORT"
copy "$tarball" "$STAGE.tar.gz"
$SSH "$HOST" "rm -rf $STAGE && mkdir -p $STAGE && tar xzf $STAGE.tar.gz -C $STAGE && rm -f $STAGE.tar.gz"

ARGS=""
if [ -n "$LAUNCHER" ]; then
    copy "$LAUNCHER" "$STAGE/xreal_launcher"
    ARGS="--launcher $STAGE/xreal_launcher"
fi
if [ "$NO_PLAYER" = 1 ]; then
    ARGS="$ARGS --no-player"
elif [ -n "$PLAYER" ]; then
    copy "$PLAYER" "$STAGE/xreal_miniplay"
    ARGS="$ARGS --player $STAGE/xreal_miniplay"
fi

$SSH "$HOST" "sh $STAGE/install.sh $ARGS"
