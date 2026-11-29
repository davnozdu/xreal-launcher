#!/bin/sh
# Просит у лаунчера экранную клавиатуру и печатает введённый текст.
#   kb-ask.sh "TITLE" "начальный текст" [файл-ответа]
# Лаунчер видит /usrdata/opt/var/kb.req, рисует клавиатуру поверх экрана,
# забирает кнопки и пишет результат в файл-ответ.
B=/usrdata/opt
REQ=$B/var/kb.req
RESP=${3:-$B/var/kb.answer}

rm -f "$RESP"
printf '%s|%s|%s\n' "${1:-TEXT}" "${2:-}" "$RESP" > "$REQ.tmp" && mv "$REQ.tmp" "$REQ" || exit 1

i=0
while [ $i -lt 900 ]; do
    if [ -f "$RESP" ]; then
        cat "$RESP"
        exit 0
    fi
    sleep 0.1
    i=$((i + 1))
done
rm -f "$REQ"
echo "kb-ask: timeout" >&2
exit 1
