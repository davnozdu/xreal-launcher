#!/bin/sh
# Обновляет каталог портала: cards.tsv и картинки из него.
# Источник задаётся в /usrdata/opt/var/portal/source.conf:  PORTAL_URL=http://nas:8080/portal
B=/usrdata/opt
P=$B/var/portal
SRC=$P/source.conf

# Либо PORTAL_URL=http://сервер/каталог, либо сервер XREAL Cloud:
#   CLOUD_SERVER=192.168.0.205   CLOUD_PASSWORD=...
# Свои карточки можно держать в $P/local.tsv: они добавляются к карточкам сервера.
PORTAL_URL=""
CLOUD_SERVER=""
CLOUD_PASSWORD=""
[ -f "$SRC" ] && . "$SRC"
if [ -z "$PORTAL_URL" ] && [ -n "$CLOUD_SERVER" ]; then
    PORTAL_URL="http://$CLOUD_SERVER:${CLOUD_CONTROL_PORT:-27180}"
    [ -n "$CLOUD_PASSWORD" ] && PORTAL_URL="$PORTAL_URL/p/$CLOUD_PASSWORD"
    PORTAL_URL="$PORTAL_URL/portal"
fi
if [ -z "$PORTAL_URL" ]; then
    echo "нет $SRC со строкой PORTAL_URL=... или CLOUD_SERVER=..."
    exit 1
fi
mkdir -p "$P/img"

TMP=$P/cards.tsv.new
if ! wget -q -T 3 -O "$TMP" "${PORTAL_URL%/}/cards.tsv"; then
    rm -f "$TMP"
    echo "не удалось скачать ${PORTAL_URL%/}/cards.tsv"
    exit 1
fi

# the catalogue goes in place first (atomically): the launcher may stop this script after
# 2.5 s, the cards then show placeholders until their pictures arrive next time
busybox awk -F'\t' '!/^#/ && NF>=4 && $4!="" {print $4}' "$TMP" > $P/.imgs
[ -f $P/local.tsv ] && busybox grep -v '^#' $P/local.tsv >> "$TMP"
mv -f "$TMP" $P/cards.tsv

# картинки: четвёртое поле каждой карточки, путь относительно каталога портала;
# загрузка в .part и переименование, чтобы оборванная запись не считалась готовой
while read -r img; do
    [ -z "$img" ] && continue
    case "$img" in /*|*..*) continue ;; esac
    [ -s "$P/$img" ] && continue
    mkdir -p "$P/$(dirname "$img")" 2>/dev/null
    if wget -q -T 5 -O "$P/$img.part" "${PORTAL_URL%/}/$img"; then
        mv -f "$P/$img.part" "$P/$img"
    else
        rm -f "$P/$img.part"; echo "нет картинки $img"
    fi
done < $P/.imgs
rm -f $P/.imgs
# картинки облачных карточек, которых больше нет в каталоге
for f in $P/img/cloud/*.png; do
    [ -e "$f" ] || continue
    busybox grep -q "img/cloud/$(basename "$f")" $P/cards.tsv || rm -f "$f"
done
echo "портал обновлён: $(busybox grep -c . $P/cards.tsv) строк, картинок: $(ls $P/img 2>/dev/null | wc -l)"
