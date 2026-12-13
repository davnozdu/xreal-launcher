# xreal-launcher

[![GitHub Sponsors](https://img.shields.io/badge/GitHub%20Sponsors-%D0%BE%D1%82%20%245-EA4AAA?labelColor=24292f&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/davnozdu) [![PayPal](https://img.shields.io/badge/PayPal-%D0%BF%D0%BE%D0%B4%D0%B4%D0%B5%D1%80%D0%B6%D0%B0%D1%82%D1%8C%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82-00457C?labelColor=0070ba&logo=paypal&logoColor=white)](https://paypal.me/davnozdu) [![ЮMoney](https://davnozdu.github.io/support/badges/yoomoney.svg)](https://yoomoney.ru/to/41001241988579)

Нативный лаунчер приложений для очков **XREAL One Pro** (Artosyn Kuiper-9411, Linux 4.9.38,
aarch64). Отдельный проект: софт на очках, который по комбинации кнопок поднимает меню и
запускает программы из каталога на внутренней памяти.

Плеер (`xreal-one-pro-player`) — соседний проект, а не общая кодовая база. Из него здесь
переиспользованы только проверенные на железе куски: инициализация OSD-слоя
(1920×1080, RGB565, VO-скейлер, MMZ-кэш) и логика кнопок на `/dev/input/event0`.

## Жесты

| Жест | Действие |
|---|---|
| 4 нажатия центральной кнопки (код 373) | открыть меню |
| 6 и больше нажатий той же кнопки | `sync` + перезагрузка очков (когда Pilot поднялся криво) |
| в меню: `+` / `-` | перемещение по списку |
| в меню: одно нажатие ALT (код 431) | запустить выбранное (OK) |
| в меню: двойной клик ALT | закрыть меню |

Внутри меню устройство захватывается `EVIOCGRAB`, поэтому ни Pilot, ни другое приложение
не видят навигацию. Вне меню захвата нет: лаунчер читает состояние кнопки через
`EVIOCGKEY`. Лаунчер продолжает распознавать жест перезагрузки во время потокового
воспроизведения. Меню приложений доступно после завершения сеанса.

## Поток с Android

Для XREAL Stream требуются лаунчер и плеер версии `v0.2.0`. Лаунчер слушает команды
на TCP 8764 и отправляет объявление на UDP 8766 только по USB. Он запускает плеер
для входящего сеанса и передаёт телефону положение, длительность и разрешение кадра.
Прямой USB Ethernet работает без включённой раздачи. Для онлайн-видео с сервером
соединяется приложение на телефоне.

## Как работает

1. Стартует из загрузочного хука (`/usrdata/run.sh` → `/usrdata/opt/rc.unslung` →
   `init.d/S50-…`), работает демоном, в простое одно чтение состояния кнопки раз в 12 мс.
2. Серия нажатий считается по фронтам: пауза больше `settle_ms` закрывает серию, и только
   тогда принимается решение — поэтому 6 нажатий не открывают меню по пути.
3. По 4 нажатиям: пересканировать каталоги приложений (`/usrdata/opt/lib/scan_apps.sh`),
   прочитать `menu.list`, остановить Pilot (`SIGSTOP`), открыть OSD-слой, нарисовать список.
4. Выбор: закрыть OSD, освободить кнопки, `fork`+`exec` приложения, дождаться выхода,
   открыть OSD снова и вернуться в список.
5. При закрытии меню — вернуть Pilot (`SIGCONT`). Пилот возвращается и при падении
   приложения (ожидание в родителе, не `SIGCHLD`).

## Конфиг `/usrdata/xreal_launcher.conf`

```
clicks_menu=4      # нажатий для меню
clicks_reboot=6    # нажатий для перезагрузки
tap_gap_ms=450     # (устарело) старое имя settle_ms
settle_ms=900      # пауза, после которой серия нажатий считается законченной
pause_pilot=1      # останавливать Pilot, пока меню/приложение активно
rgb565=1           # 1 = RGB565 + VO-скейлер (как плеер), 0 = ARGB8888
window_percent=50  # размер окна меню в процентах от кадра (30..100), окно по центру
gesture_key=373    # кнопка жеста: 373 = центральная (по умолчанию), 431 = ALT
menu_key=431       # кнопка в меню: 1 нажатие = OK, 2 нажатия = закрыть
```

## Каталог приложений

Лаунчер ничего не знает про конкретные программы — он показывает то, что нашёл
`scan_apps.sh`, и запускает `exec` с `args`/`env` из записи.

```
/usrdata/opt/apps/<file>              любой исполняемый файл (ELF или скрипт)
/usrdata/opt/packages/<id>/app.conf   запись с метаданными
/usrdata/opt/var/menu.list            TSV: id, name, exec, args, env, kind, dir, ext
/usrdata/opt/var/menu.json            те же данные в JSON (для внешних инструментов)
```

`app.conf` — обычные `key=value`:

```
name=Video Player
exec=/usrdata/opt/packages/player/xreal_miniplay
args=--hwdecode
env=LD_LIBRARY_PATH=/lib:/usr/lib:/usrdata/pilot/bin
kind=video
dir=/media_data
ext=mp4 mkv avi mov jpg
```

Проверить список без очков нельзя, но на очках это одна команда:
`/usrdata/opt/lib/scan_apps.sh` печатает `menu.json` и пишет оба файла.

## Сборка

Локально не собираем — только CI (как и для плеера):

```
gh workflow run build.yml -R davnozdu/xreal-launcher --ref main
gh run download <run-id> -R davnozdu/xreal-launcher -n xreal-launcher-arm64 -D dist
```

`build.py` собирает `aarch64` бинарник линковкой против сгенерированных заглушек libc/libdl
(версии символов GLIBC_2.17, как в прошивке), CRT-старт `_start` → `__libc_start_main`.
Остальные библиотеки (`libdisplayservice.so`, `libhal_sys.so`) подгружаются через `dlopen`
на устройстве, поэтому в `DT_NEEDED` их нет.

## Установка на очки

Три установщика, по одному на ОС; сами скачивают релизы с GitHub и проверяют sha256:

```sh
./device/install-mac.sh                                     # macOS
./device/install-linux.sh                                   # Linux
.\device\install-windows.ps1                                # Windows (PowerShell)
```

Общие флаги: `-h/--host`, `-p/--port` (2222 если очки в телефоне), `-k/--key`, `--tag v0.1.1`,
`--launcher путь`, `--player путь`, `--no-player`, `--no-verify`. Подробности — `device/README.md`.

Вручную, если нужен только бинарник:

```
scp dist/xreal_launcher root@169.254.1.1:/usrdata/opt/bin/xreal_launcher.new
ssh root@169.254.1.1 'mv -f /usrdata/opt/bin/xreal_launcher.new /usrdata/opt/bin/xreal_launcher; \
  chmod +x /usrdata/opt/bin/xreal_launcher; /usrdata/opt/bin/optctl start S50-launcher'
```

Копировать поверх работающего бинарника нельзя (`Text file busy`): сначала `*.new`, потом
`mv -f` — rename подменяет имя, старый процесс доигрывает старый inode.

`/usrdata/opt/init.d/S50-launcher` — сервис, который поднимается загрузочным хуком. Шелл-демон
`keytrigger.sh` должен быть выключен (`init.d/S50-keytrigger.off`): оба считают одни и те же
нажатия.

## Интернет через USB-хост

Очки поднимают два линка к хосту (`usb0` 169.254.2.1, `usb1` 169.254.1.1) и сами раздают
адреса (`dhcpd`, конфиг `/etc/dhcpd.conf`, lease-файл `/tmp/dhcpd.lease`). Аплинк берётся
двумя способами, `device/net.sh` пробует их по очереди:

1. **tether (телефон с раздачей по USB).** Телефон поднимает на линке DHCP-сервер, очки берут
   лиз через `udhcpc` (`device/udhcpc.script`): адрес, шлюз и DNS приходят от телефона, NAT
   делает его же tethering. На телефоне настраивать ничего не нужно.
2. **host (ПК/мак без DHCP).** Очки остаются сервером, хост получает 169.254.1.10, этот адрес
   читается из собственного lease-файла и становится default route. Хост должен делать NAT
   (на macOS — `pf`).

Сервис `device/S45-net` держит это в актуальном состоянии: маршрут и `resolv.conf`
переставляются при появлении линка, проверка `ping 1.1.1.1` + HTTP идёт раз в минуту (при
обрыве — раз в 15 с), всё пишется в `/usrdata/opt/var/log/net.log`.

Статус на самих очках: пункт **Network status** в меню (`app.conf` с `exec=@net`,
`kind=system`). Такую страницу рисует сам лаунчер (`exec` начинается с `@`), внешнего
бинарника не нужно; ALT — проверить заново, двойной ALT — закрыть, раз в 6 с обновляется сама.
Тот же отчёт в консоли: `/usrdata/opt/net.sh --status`.

## Диагностика кнопок

`xreal_launcher --dump 240` пишет в `launcher.log` каждый `EV_KEY`, который приходит с
`/dev/input/event0`: `dump: key 431 down` / `up, held=130 ms`. Так проверяются коды и тайминги
без догадок. Коды, измеренные на этом устройстве: 373 — центральная, 431 — ALT, 103 — «+»,
108 — «−».

## Частота процессора

Обычная 2D-картинка по DP плавная уже на 504 МГц (pilot — 54 % ядра), AI HDR и 2D→3D
поднимают частоту сами: pilot пишет `scaling_max_freq` через `libpower` (1584 на
переключении, 1272 в работе). Демон `cpufreqd.sh` держит 504 для DP и поднимает потолок,
если pilot уходит выше 85 % ядра.

Пока DP-видео нет — частота **не трогается вообще** (штатные 1272), и сервис стартует
через 20 с после загрузки: раньше в этом окне стоял `ondemand 408..1272`, и именно он ломал
подключение к телефону (очки не энумерировались, линзы чёрные, помогало только перетыкание;
на маке тот же экземпляр работал всегда). Замеры, пороги, ручки в
`/usrdata/opt/cpufreq.conf` и откат — `docs/cpufreq.md`.

## Статус

- Проверено на железе: меню по 4 нажатиям центральной, окно 50% по центру, навигация «+»/«−»,
  OK/закрытие на ALT, `scan_apps.sh` и `menu.list`/`menu.json`, запуск приложения из меню
  (плеер стартует и падает на аудиопотоке — известная проблема самого плеера), `SIGSTOP`
  и `SIGCONT` для Pilot, отсутствие `EVIOCGRAB` у Pilot.
- Не проверено: перезагрузка по 6 нажатиям (код есть, жест не тестировали), работа меню при
  живом плеере (плеер держит `EVIOCGRAB` на event0 и те же слои).
- Грабли, на которые уже наступили: ре-отправка одного и того же OSD-буфера оставляет экран
  замороженным (нужна ротация `current` при каждой отправке); фиксированная пауза 450 мс между
  нажатиями дробит серию (нужен `settle_ms`); привязка ALT в меню к `gesture_key` ломает меню
  при переносе жеста на другую кнопку (нужен отдельный `menu_key`).

## Поддержать проект

Проект делается в свободное время и бесплатно. Если он сэкономил вам время — можно отблагодарить:

[![GitHub Sponsors](https://img.shields.io/badge/GitHub%20Sponsors-%D0%BE%D1%82%20%245-EA4AAA?labelColor=24292f&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/davnozdu) [![PayPal](https://img.shields.io/badge/PayPal-%D0%BF%D0%BE%D0%B4%D0%B4%D0%B5%D1%80%D0%B6%D0%B0%D1%82%D1%8C%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82-00457C?labelColor=0070ba&logo=paypal&logoColor=white)](https://paypal.me/davnozdu) [![ЮMoney](https://davnozdu.github.io/support/badges/yoomoney.svg)](https://yoomoney.ru/to/41001241988579)

Спонсорство по желанию: код и релизы остаются открытыми для всех.
