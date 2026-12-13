#!/bin/sh
# postinst пакета launcher (xreal-pkg). Окружение: XPKG_ROOT U OPT ID VERSION OLD_VERSION WORK.
# Файлы уже разложены; здесь только то, что лежит вне /usrdata, и разовые действия.
R=${XPKG_ROOT:-}
say() { echo "launcher-postinst: $*"; }
mkdir -p "$OPT/var/log" "$OPT/var/portal/img" "$OPT/apps" "$OPT/packages"

# 1. хук загрузки: вендорский /usr/usrdata/run.sh (rootfs) зовёт наш /usrdata/run.sh.
#    Сохраняем исходный скрипт до первого изменения.
H=$R/usr/usrdata/run.sh
if [ -f "$H" ]; then
    if ! grep -q 'user hook: /usrdata/run.sh' "$H"; then
        [ -f "$OPT/var/vendor-run.sh.orig" ] || cp "$H" "$OPT/var/vendor-run.sh.orig"
        printf '\n# --- user hook: /usrdata/run.sh (added by xreal-installer; vendor lines above untouched) ---\nif [ -e "/usrdata/run.sh" ]; then\n    . /usrdata/run.sh &\nfi\n' >> "$H"
        say "boot hook added to /usr/usrdata/run.sh"
        touch "$WORK/reboot-required"
    fi
elif [ -d "$R/usr/usrdata" ]; then
    printf '#!/bin/sh\n# --- user hook: /usrdata/run.sh (added by xreal-installer) ---\nif [ -e "/usrdata/run.sh" ]; then\n    . /usrdata/run.sh &\nfi\n' > "$H"
    chmod 755 "$H"; say "boot hook file created"; touch "$WORK/reboot-required"
else
    say "WARNING: no /usr/usrdata on this firmware - services will not start at boot"
fi

# 2. mdev: реакция на кабель вместо опроса
M=$OPT/share/launcher/mdev.conf.append
if [ -f "$M" ]; then
    while read -r line; do
        case "$line" in ""|\#*) continue ;; esac
        hook=$(echo "$line" | awk '{print $NF}')
        grep -qF "$hook" "$R/etc/mdev.conf" 2>/dev/null || { echo "$line" >> "$R/etc/mdev.conf" && say "mdev rule for $hook added"; }
    done < "$M"
fi

# 3. старый демон кнопки считал те же нажатия - выключен
[ -f "$OPT/init.d/S50-keytrigger" ] && mv -f "$OPT/init.d/S50-keytrigger" "$OPT/init.d/S50-keytrigger.off"

# 4. журналы короткие: очки теряют питание при отключении кабеля
for f in "$OPT/var/log/net.log" "$OPT/var/log/boot.log" "$OPT/var/log/scan.log"; do
    [ -f "$f" ] && [ "$(wc -c < "$f")" -gt 32768 ] && { tail -n 200 "$f" > "$f.tmp" && mv -f "$f.tmp" "$f"; }
done

# PCM requires the exact firmware ABI. Keep an existing preload hook intact.
A=$R/etc/services/audio_service/run
S=$R/usr/usrdata/bin/audio_service
if [ -f "$A" ] && [ -f "$S" ] && [ "$(md5sum "$S" | cut -d' ' -f1)" = 0af86b9930f9080a9f0701d09ef2b81b ]; then
    if ! grep -q xreal_audio_shim.so "$A" && grep -qx 'exec audio_service' "$A" && ! grep -q LD_PRELOAD "$A"; then
        [ -f "$OPT/var/audio-run.orig" ] || cp -p "$A" "$OPT/var/audio-run.orig" || exit 1
        sed '/^exec audio_service$/i\
[ ! -e /usrdata/opt/var/no-audio-shim ] && [ -f /usrdata/opt/lib/xreal_audio_shim.so ] && export LD_PRELOAD=/usrdata/opt/lib/xreal_audio_shim.so
' "$A" > "$A.pcm-new" && chmod 755 "$A.pcm-new" && mv "$A.pcm-new" "$A" || exit 1
    fi
    if grep -q xreal_audio_shim.so "$A"; then
        L=$OPT/var/audio-latency-ms
        if [ ! -s "$L" ] || [ "$(cat "$L")" = 460 ]; then echo 140 > "$L"; fi
    fi
else
    say "Unknown audio_service build. Direct PCM requires firmware verification."
fi

# 5. системные службы (сеть, звук, CPU, DP-хост) подхватываются при загрузке:
#    перезапуск на ходу мог бы оставить очки без картинки, поэтому - перезагрузка.
touch "$WORK/reboot-required"
sync
exit 0
