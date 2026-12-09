#!/bin/sh
# Static aarch64 nano + mc (with mcedit) for the glasses, built in an Alpine (musl) container:
#   docker run --rm -v "$PWD:/w" -w /w arm64v8/alpine:3.20 sh tools/build-console-tools.sh
# Result: dist/xreal-console-tools.tar.gz, unpacked by install.sh into /usrdata/opt/tools
# (busybox already has vi; nothing on the glasses provides a terminfo database, so it ships too).
set -eu
NANO=8.2
MC=4.8.32
PREFIX=/usrdata/opt/tools
OUT=$(pwd)/dist
STAGE=/tmp/stage
apk add --no-cache build-base pkgconf curl xz perl ncurses-dev ncurses-static ncurses-terminfo-base \
    ncurses-terminfo glib-dev glib-static pcre2-dev gettext-dev gettext-static libffi-dev zlib-static \
    linux-headers >/dev/null
mkdir -p /tmp/src "$STAGE" "$OUT"
cd /tmp/src
# GNU mirror first (nano-editor.org did not answer from GitHub runners), upstream second
{ curl -fsSL --retry 3 --connect-timeout 20 "https://ftpmirror.gnu.org/nano/nano-$NANO.tar.xz" ||
  curl -fsSL --retry 3 --connect-timeout 20 "https://www.nano-editor.org/dist/v8/nano-$NANO.tar.xz"; } | tar xJ
curl -fsSL "https://ftp.osuosl.org/pub/midnightcommander/mc-$MC.tar.xz" | tar xJ

cd "/tmp/src/nano-$NANO"
./configure --prefix="$PREFIX" --disable-nls --disable-libmagic --disable-speller \
    LDFLAGS=-static >/dev/null
make -j"$(nproc)" >/dev/null
make install DESTDIR="$STAGE" >/dev/null

cd "/tmp/src/mc-$MC"
PKG_CONFIG="pkg-config --static" ./configure --prefix="$PREFIX" --sysconfdir="$PREFIX/etc" \
    --with-screen=ncurses --without-x --without-gpm-mouse --disable-nls --disable-vfs-sftp \
    --disable-vfs-smb --disable-doxygen-doc --disable-aspell --without-subshell \
    LDFLAGS=-static >/dev/null
# libtool drops a plain -static at link time: -all-static makes mc really static
make -j"$(nproc)" LDFLAGS=-all-static >/dev/null
make install DESTDIR="$STAGE" LDFLAGS=-all-static >/dev/null

R="$STAGE$PREFIX"
strip "$R/bin/nano" "$R/bin/mc"
rm -rf "$R/share/man" "$R/share/info" "$R/share/doc" "$R/share/locale" "$R/share/mc/help/mc.hlp."*
mkdir -p "$R/share/terminfo"
for t in x/xterm x/xterm-256color x/xterm-color v/vt100 v/vt220 l/linux s/screen s/screen-256color \
         t/tmux t/tmux-256color d/dumb a/ansi; do
    if [ -e "/usr/share/terminfo/$t" ]; then mkdir -p "$R/share/terminfo/${t%/*}"; cp -L "/usr/share/terminfo/$t" "$R/share/terminfo/$t"; fi
done
# nano: syntax colouring on, mouse off, no backup files next to configs
cat > "$R/etc/nanorc" <<'EOF'
include "/usrdata/opt/tools/share/nano/*.nanorc"
set nowrap
set tabsize 4
set historylog
EOF
for b in nano mc; do
    if readelf -l "$R/bin/$b" | grep -q INTERP; then echo "$b is not static"; exit 1; fi
done
ls -la "$R/bin"
"$R/bin/nano" --version | head -1
TERMINFO="$R/share/terminfo" "$R/bin/mc" --version | head -1
tar czf "$OUT/xreal-console-tools.tar.gz" -C "$STAGE/usrdata/opt" tools
ls -la "$OUT/xreal-console-tools.tar.gz"
