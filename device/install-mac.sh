#!/bin/sh
# install-mac.sh - install the launcher (and the player) on the glasses from macOS.
#
#   ./device/install-mac.sh                                  # glasses in the Mac
#   ./device/install-mac.sh -h root@172.16.1.246 -p 2222     # through the phone
#   ./device/install-mac.sh --tag v0.2.0                     # pin a release
#   ./device/install-mac.sh --launcher dist/xreal_launcher   # use a local build
#   ./device/install-mac.sh --no-player                      # launcher only
#
# By default it downloads the newest GitHub releases:
#   davnozdu/xreal-launcher        -> xreal_launcher, audq, vbtool
#   davnozdu/xreal-one-pro-player  -> xreal_miniplay
# both verified against the SHA256SUMS.txt asset of the same release.
#
# Needs only what macOS ships: sh, tar, ssh, scp, curl. No brew packages.

set -e
HERE=$(cd "$(dirname "$0")" && pwd)

REPO_LAUNCHER=davnozdu/xreal-launcher
REPO_PLAYER=davnozdu/xreal-one-pro-player
ASSET_LAUNCHER=xreal_launcher
ASSET_AUDQ=audq
ASSET_MOUSE=xrealmouse
ASSET_TIMESYNC=xreal_timesync
ASSET_TOOLS=xreal-console-tools.tar.gz
ASSET_VBTOOL=vbtool
ASSET_PLAYER=xreal_miniplay

HOST=root@169.254.1.1
PORT=22
KEY=${XREAL_KEY:-$HOME/.ssh/xreal_onepro_rsa}
LAUNCHER=""
AUDQ=""
MOUSE=""
TIMESYNC=""
VBTOOL=""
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
        --audq) AUDQ=$2; shift 2 ;;
        --mouse) MOUSE=$2; shift 2 ;;
        --vbtool) VBTOOL=$2; shift 2 ;;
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

# GitHub releases of the player live in a private repo, so an anonymous download
# gets a 404 there. If the gh CLI is installed and logged in, use it (it carries
# the token); otherwise fall back to the plain public URL, which is what works
# for repos that are public.
gh_download() {   # gh_download <repo> <asset> <dest>
    command -v gh >/dev/null 2>&1 || return 1
    gh auth status >/dev/null 2>&1 || return 1
    dl=$(dirname "$3")
    mkdir -p "$dl"
    if [ -n "$TAG" ]; then
        ( cd "$dl" && gh release download "$TAG" -R "$1" -p "$2" --clobber ) >/dev/null 2>&1 || return 1
    else
        ( cd "$dl" && gh release download -R "$1" -p "$2" --clobber ) >/dev/null 2>&1 || return 1
    fi
    [ -s "$dl/$2" ] || return 1
    [ "$dl/$2" = "$3" ] || mv -f "$dl/$2" "$3"
    return 0
}

grab() {   # grab <repo> <asset> <dest>
    url=$(release_url "$1" "$2")
    if gh_download "$1" "$2" "$3"; then
        say "got $2 via gh (authenticated)"
    else
        say "downloading $url"
        fetch "$url" "$3" || die "download failed - private repo without a token, or no release yet ($url)"
    fi
    [ "$VERIFY" = 1 ] || return 0

    sums="$3.sums"
    if gh_download "$1" SHA256SUMS.txt "$sums"; then
        :
    elif ! fetch "$(release_url "$1" SHA256SUMS.txt)" "$sums" 2>/dev/null; then
        say "warning - no SHA256SUMS.txt in the release, skipping the check"
        return 0
    fi
    want=$(awk -v a="$2" '$0 ~ a {print $1; exit}' "$sums")
    [ -n "$want" ] || want=$(awk 'NR==1 {print $1}' "$sums")
    have=$(sha256_of "$3")
    rm -f "$sums"
    [ "$want" = "$have" ] || die "sha256 mismatch for $2 (want $want, got $have)"
    say "sha256 ok for $2"
}

TMP=$(mktemp -d "${TMPDIR:-/tmp}/xl-install.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM

if [ -z "$LAUNCHER" ]; then
    LAUNCHER=$TMP/$ASSET_LAUNCHER
    grab "$REPO_LAUNCHER" "$ASSET_LAUNCHER" "$LAUNCHER"
fi
if [ -z "$AUDQ" ]; then
    AUDQ=$TMP/$ASSET_AUDQ
    if ! ( grab "$REPO_LAUNCHER" "$ASSET_AUDQ" "$AUDQ" ); then
        say "audq unavailable in the selected release"
        AUDQ=""
    fi
fi
if [ -z "$VBTOOL" ]; then
    VBTOOL=$TMP/$ASSET_VBTOOL
    if ! ( grab "$REPO_LAUNCHER" "$ASSET_VBTOOL" "$VBTOOL" ); then
        say "vbtool unavailable in the selected release - 1080p streams stay limited"
        VBTOOL=""
    fi
fi
# AirMouse daemon and the SNTP clock sync: optional, older releases do not have them
if [ -z "$MOUSE" ]; then
    MOUSE=$TMP/$ASSET_MOUSE
    ( grab "$REPO_LAUNCHER" "$ASSET_MOUSE" "$MOUSE" ) || { say "xrealmouse not in this release"; MOUSE=""; }
fi
TIMESYNC=$TMP/$ASSET_TIMESYNC
( grab "$REPO_LAUNCHER" "$ASSET_TIMESYNC" "$TIMESYNC" ) || TIMESYNC=""
TOOLS=$TMP/$ASSET_TOOLS
( grab "$REPO_LAUNCHER" "$ASSET_TOOLS" "$TOOLS" ) || TOOLS=""
if [ "$NO_PLAYER" = 0 ] && [ -z "$PLAYER" ]; then
    PLAYER=$TMP/$ASSET_PLAYER
    # the player repo is private: without gh/token this 404s, and that must not
    # stop the launcher from being installed
    if ! ( grab "$REPO_PLAYER" "$ASSET_PLAYER" "$PLAYER" ); then
        say "player skipped (private repo, no gh login) - launcher only"
        PLAYER=""
    fi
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
if [ -n "$AUDQ" ]; then
    copy "$AUDQ" "$STAGE/audq"
    ARGS="$ARGS --audq $STAGE/audq"
fi
if [ -n "$VBTOOL" ]; then
    copy "$VBTOOL" "$STAGE/vbtool"
    ARGS="$ARGS --vbtool $STAGE/vbtool"
fi
if [ -n "$MOUSE" ]; then
    copy "$MOUSE" "$STAGE/xrealmouse"
    ARGS="$ARGS --mouse $STAGE/xrealmouse"
fi
if [ -n "$TIMESYNC" ]; then
    copy "$TIMESYNC" "$STAGE/xreal_timesync"   # install.sh picks it up next to itself
fi
if [ -n "$TOOLS" ]; then
    copy "$TOOLS" "$STAGE/$ASSET_TOOLS"         # nano + mc, unpacked by install.sh
fi
if [ "$NO_PLAYER" = 1 ]; then
    ARGS="$ARGS --no-player"
elif [ -n "$PLAYER" ]; then
    copy "$PLAYER" "$STAGE/xreal_miniplay"
    ARGS="$ARGS --player $STAGE/xreal_miniplay"
fi

$SSH "$HOST" "sh $STAGE/install.sh $ARGS"
