#!/bin/sh
# Обновляет каталог портала: cards.tsv и картинки из него.
# Источник задаётся в /usrdata/opt/var/portal/source.conf:  PORTAL_URL=http://nas:8080/portal
B=/usrdata/opt
P=$B/var/portal
SRC=$P/source.conf

PORTAL_URL=""
[ -f "$SRC" ] && . "$SRC"
if [ -z "$PORTAL_URL" ]; then
    echo "нет $SRC со строкой PORTAL_URL=http://сервер/каталог"
    exit 1
fi
mkdir -p "$P/img"

TMP=$P/cards.tsv.new
if ! wget -q -O "$TMP" "${PORTAL_URL%/}/cards.tsv"; then
    rm -f "$TMP"
    echo "не удалось скачать ${PORTAL_URL%/}/cards.tsv"
    exit 1
fi

# картинки: четвёртое поле каждой карточки, путь относительно каталога портала
busybox awk -F'\t' '!/^#/ && NF>=4 && $4!="" {print $4}' "$TMP" > $P/.imgs
while read -r img; do
    [ -z "$img" ] && continue
    [ -s "$P/$img" ] && continue
    mkdir -p "$P/$(dirname "$img")" 2>/dev/null
    wget -q -O "$P/$img" "${PORTAL_URL%/}/$img" || { rm -f "$P/$img"; echo "нет картинки $img"; }
done < $P/.imgs
rm -f $P/.imgs

mv -f "$TMP" $P/cards.tsv
echo "портал обновлён: $(busybox grep -c . $P/cards.tsv) строк, картинок: $(ls $P/img 2>/dev/null | wc -l)"
