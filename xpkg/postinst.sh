#!/bin/sh
# postinst пакета launcher (xreal-pkg). Окружение: XPKG_ROOT U OPT ID VERSION OLD_VERSION WORK.
# Файлы уже разложены; здесь только то, что лежит вне /usrdata, и разовые действия.
R=${XPKG_ROOT:-}
say() { echo "launcher-postinst: $*"; }
mkdir -p "$OPT/var/log" "$OPT/var/portal/img" "$OPT/apps" "$OPT/packages"

# 1. хук загрузки: вендорский /usr/usrdata/run.sh (rootfs) зовёт наш /usrdata/run.sh.
#    Это единственное изменение вне /usrdata; вендорские строки не трогаем.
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

# 5. системные службы (сеть, звук, CPU, DP-хост) подхватываются при загрузке:
#    перезапуск на ходу мог бы оставить очки без картинки, поэтому - перезагрузка.
touch "$WORK/reboot-required"
sync
exit 0
