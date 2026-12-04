# device/ — что ставится на очки

Дерево повторяет то, что должно оказаться на устройстве. Бинарник лаунчера в репозитории не
лежит: его собирает GitHub Actions (`.github/workflows/build.yml`) и передаёт установщику.

## Установка

Три установщика под три ОС, флаги одинаковые:

    ./device/install-mac.sh                 # macOS
    ./device/install-linux.sh               # Linux
    ./device/install-windows.ps1            # Windows (PowerShell)

    -h/--host    root@169.254.1.1       адрес очков (по умолчанию — кабель в ПК)
    -p/--port    22                     порт (2222, если очки в телефоне через DNAT)
    -k/--key     ~/.ssh/xreal_onepro_rsa ssh-ключ
    --tag        v0.1.1                 зафиксировать версию релиза
    --launcher   путь                   своя сборка вместо релизной
    --player     путь                   свой плеер вместо релизного
    --no-player                         не ставить плеер
    --no-verify                         не проверять sha256

По умолчанию установщик сам скачивает свежие релизы с GitHub:

    davnozdu/xreal-launcher        -> xreal_launcher     (публичный репозиторий)
    davnozdu/xreal-one-pro-player  -> xreal_miniplay     (приватный)

Каждый файл сверяется с `SHA256SUMS.txt` того же релиза. Приватный репозиторий плеера
анонимно отдаёт 404, поэтому если установлен и залогинен `gh` CLI — скачивание идёт через него
(он несёт токен); без `gh` ставится только лаунчер, с предупреждением.

Дальше установщик пакует дерево `device/`, кладёт его на очки в `/tmp/xl-deploy` и запускает
`install.sh`: файлы и права, конфиг (только если его ещё нет), правило mdev, сборка списка
приложений, перезапуск сервисов, статус сети в конце. Повторный запуск безопасен.

## Состав

    opt/net.sh                          аплинк: tether (udhcpc) или host (lease от своего dhcpd)
    opt/udhcpc.script                   обработчик лиза: адрес, маршрут, DNS
    opt/net-event.sh                    хук mdev: реакция на втыкание кабеля
    opt/lib/scan_apps.sh                сборка menu.list / menu.json
    opt/init.d/S45-net                  сервис: держит сеть в актуальном состоянии
    opt/init.d/S46-timesync             сервис: синхронизирует часы при появлении сети
    opt/init.d/S50-launcher             сервис: сам лаунчер
    opt/packages/netstatus/app.conf     пункт меню "Network status" (exec=@net, рисует лаунчер)
    etc/xreal_launcher.conf             конфиг лаунчера (ставится только если его нет)
    etc/mdev.conf.append                строка для /etc/mdev.conf

## Что где лежит на устройстве

    /usrdata/opt/bin/xreal_launcher     бинарник (CI)
    /usrdata/opt/net.sh                 сеть
    /usrdata/opt/udhcpc.script
    /usrdata/opt/net-event.sh
    /usrdata/opt/lib/scan_apps.sh
    /usrdata/opt/init.d/S45-net
    /usrdata/opt/init.d/S46-timesync
    /usrdata/opt/init.d/S50-launcher
    /usrdata/opt/packages/netstatus/app.conf
    /usrdata/opt/var/menu.list          список приложений
    /usrdata/opt/var/log/net.log        сеть: лизы, маршрут, проверки
    /tmp/launcher.log                    лаунчер: старт, жесты, запуск приложений (tmpfs, RAM)
    /usrdata/xreal_launcher.conf        настройки лаунчера
    /etc/mdev.conf                      правило usb[01] -> net-event.sh

## Сеть: два режима и события

`net.sh` выбирает аплинк сам:

1. **tether** — телефон с раздачей по USB держит DHCP на линке; очки берут лиз `udhcpc` на
   `usb0`, получают адрес, шлюз и DNS, NAT делает телефон. Настраивать телефон не нужно.
2. **host** — ПК/мак без DHCP; очки остаются сервером (`/etc/services/dhcpd`,
   `/tmp/dhcpd.lease`), адрес хоста из lease-файла становится default route, NAT — на хосте
   (на macOS `pf`).

Событие вместо опроса: правило mdev на `usb[01]` запускает `net-event.sh --once` в момент,
когда интерфейс появляется или меняется. Проверено: после `echo change > /sys/class/net/usb0/uevent`
маршрут восстанавливается в ту же секунду. Постоянный цикл остаётся страховкой (300 с при
рабочей сети, 30 с при обрыве).

Локальная сеть при tether-режиме видна: очки ходят в LAN телефона через его NAT (проверено с
очков — `ping 172.16.1.1` и `172.16.1.229`, HTTP-страница роутера 664 байта, обратный DNS
`172.16.1.229 -> Mac.lan`). Подсети, которые телефон не маршрутизирует (у нас 192.168.0.0/24),
недоступны — это топология сети, а не очки.

Статус на очках: меню → **Network status**. В консоли: `/usrdata/opt/net.sh --status`.
