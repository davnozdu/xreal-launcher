#!/bin/sh
# Открывает страницу в NetSurf (framebuffer-сборка Debian stretch, подложена в
# /usrdata/opt/netsurf). Пока это заготовка: NetSurf ещё не умеет выводить кадр
# в наш слой, поэтому запуск логируется и сразу выходит.
NS=/usrdata/opt/netsurf
if [ ! -x "$NS/usr/bin/netsurf-fb" ]; then
    echo "portal-browser: нет $NS/usr/bin/netsurf-fb"
    exit 1
fi
export LD_LIBRARY_PATH="$NS/lib/aarch64-linux-gnu:$NS/usr/lib/aarch64-linux-gnu"
echo "portal-browser: откроется $1 (вывод в слой пока не подключён)"
exit 1
