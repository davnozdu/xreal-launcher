#!/bin/sh
# make-xpkg.sh VERSION DIST OUT.tar.gz - пакет launcher для xreal-pkg (раскладка от /usrdata).
# DIST: собранные CI бинарники (xreal_launcher, xrealmouse, vbtool, audq, xreal_audiod,
# xreal_timesync, xreal_als, xrealkbd, setlo, dpgdc, edidtool, phost, sixd, xreal_fpsguard, *.so,
# xreal-console-tools.tar.gz).
set -eu
VER=$1; D=$(cd "$2" && pwd); OUT=$3
HERE=$(cd "$(dirname "$0")/.." && pwd)
S=$(mktemp -d); P=$S/root
mkdir -p "$P/pkg" "$P/opt" "$P/bin"
echo launcher > "$P/pkg/ID"; echo "$VER" > "$P/pkg/VERSION"
cp "$HERE/xpkg/postinst.sh" "$P/pkg/postinst.sh"; cp "$HERE/xpkg/conffiles" "$P/pkg/conffiles"

cp -R "$HERE/device/opt/." "$P/opt/"
rm -rf "$P/opt/packages/player"                  # ставит пакет player
cp "$HERE/device/run.sh" "$P/run.sh"
cp "$HERE/device/etc/xreal_launcher.conf" "$P/xreal_launcher.conf"
mkdir -p "$P/opt/share/launcher"; cp "$HERE/device/etc/mdev.conf.append" "$P/opt/share/launcher/"
echo "dp_max=504000" > "$P/opt/cpufreq.conf"

mkdir -p "$P/opt/bin" "$P/opt/lib" "$P/opt/var" "$P/opt/phost"
for b in xreal_launcher xrealmouse vbtool audq xreal_audiod xreal_timesync xreal_als xrealkbd setlo xreal_fpsguard; do
    install -m 755 "$D/$b" "$P/opt/bin/$b"
done
install -m 755 "$D/dpgdc" "$P/opt/var/dpgdc"
install -m 755 "$D/edidtool" "$P/opt/var/edidtool"
install -m 755 "$D/phost" "$P/opt/phost/phost"
install -m 755 "$D/sixd" "$P/opt/phost/sixd"
for l in xreal_audio_shim.so libxrealcomp.so libgdchook.so; do install -m 644 "$D/$l" "$P/opt/lib/$l"; done

# nano + mc со своим terminfo; обёртки в /usrdata/bin (он в PATH root)
tar xzf "$D/xreal-console-tools.tar.gz" -C "$P/opt"
for t in nano mc mcedit mcview; do
    printf '#!/bin/sh\nexport TERMINFO=/usrdata/opt/tools/share/terminfo\n[ -n "$TERM" ] && [ "$TERM" != dumb ] || export TERM=xterm-256color\nexec /usrdata/opt/tools/bin/%s "$@"\n' "$t" > "$P/bin/$t"
    chmod 755 "$P/bin/$t"
done
find "$P" -name '*.sh' -exec chmod 755 {} +
chmod 755 "$P"/opt/init.d/* "$P/run.sh" "$P/opt/rc.unslung" "$P/opt/bin/optctl" "$P/opt/trigger.action"
( cd "$P" && tar czf "$OUT" --owner=0 --group=0 pkg opt bin run.sh xreal_launcher.conf )
rm -rf "$S"
tar tzf "$OUT" | wc -l
