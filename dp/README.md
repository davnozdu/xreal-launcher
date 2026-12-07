# DP без Pilot + штатный 3DoF (исследование и рабочие инструменты)

Сборка (macOS, zig):
```
zig cc -target aarch64-linux-gnu.2.17 -O2 -o dpgdc dp/dpgdc.c -ldl -lpthread -lm      # -> /usrdata/opt/var/dpgdc
zig cc -target aarch64-linux-gnu.2.17 -O1 -o phost dp/phost.c -ldl -lm -lpthread     # -> /usrdata/opt/phost/phost
zig cc -target aarch64-linux-gnu.2.17 -O2 -shared -fPIC -o libgdchook.so dp/pilot-hook/gdchook.c -ldl -lpthread
```
Данные конкретного устройства в репозиторий НЕ входят (калибровка с серийным номером, таблицы GDC
из MMZ Pilot): `/usrdata/opt/var/gdc/{warp,mesh,weight}{0,1}.bin`, `/usrdata/opt/phost/{calib,user,device}.json`
снимаются с самих очков (gdcdump / gdchook `dump_blobs`, см. §4 и §9).
`dp/tools/restart_pilotfree.sh` вызывает ssh-обёртку `g.sh` (ssh root@169.254.1.1 с ключом) — путь поправить под себя.

# DP в линзах без Pilot — рабочий рецепт (XREAL One Pro, 2026-12-07)

Итог: картинка DisplayPort выводится в оба глаза при **полностью выгруженном Pilot**.
Пользователь подтвердил: «чисто и плавно», без фантомов, линзы затемнены одинаково.
DP 60 fps, VO 120 Гц, `dpgdc` RSS ≈ 8 МБ, CPU ≈ 0–2 %, свободно ≈ 158 МБ RAM (с Pilot ≈ 31 МБ).

Исходники: `frameprobe/` (не git). Главное: `frameprobe/dpgdc.c` + `frameprobe/gdc_templates.h`.
Резервные копии: `frameprobe/gdc/` (таблицы GDC, логи Pilot, снимки регистров), `frameprobe/xreboot.sh`.

---

## 1. Как запустить (по шагам)

1. Таблицы GDC на очках: `/usrdata/opt/var/gdc/{warp0,warp1,mesh0,mesh1,weight0,weight1}.bin`
   (копия на Mac — `frameprobe/gdc/*.bin`; если пропали — залить обратно `cat > ...`).
2. Сборка на Mac:
   ```sh
   cd frameprobe
   zig cc -target aarch64-linux-gnu.2.17 -O2 -Werror=implicit-function-declaration -o dpgdc dpgdc.c -ldl
   ```
3. Установка: `ssh root@169.254.1.1 'cat > /usrdata/opt/var/dpgdc; chmod +x /usrdata/opt/var/dpgdc' < dpgdc`
   (ssh-обёртка: ключ `~/.ssh/xreal_onepro_rsa`, `-o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa`).
4. **Очки должны загрузиться без Pilot** (после выхода Pilot состояние VO/GDC «осиротевшее» внутри
   `mpp_service.app`, перехватить его нельзя):
   ```sh
   touch /etc/services/pilot/down; sync
   (setsid /usrdata/opt/xreboot.sh >/dev/null 2>&1 &)     # перезагрузка по ssh
   # после загрузки:
   rm -f /etc/services/pilot/down; sync                   # чтобы следующая загрузка была обычной
   ```
5. Запуск:
   ```sh
   cd /tmp; (OWNER=1 CBMODE=1 CBEV1=1 HOLD=3 TMO=500 SECS=1800 /usrdata/opt/var/dpgdc > /usrdata/opt/var/dpgdc.log 2>&1 &)
   ```
   Норма в логе: `EC both lenses 253 rc=0`, `NRDisplaySetPipelineInfo rc=0`,
   `t=5s 60.0 fps, fails 0, proc errors 0, cb vo0 e1/2/4 0/0/598 vo1 599/4791/0 cberr 0`.

### Перезагрузка по ssh (`/usrdata/opt/xreboot.sh`, копия `frameprobe/xreboot.sh`)
`kill -1 1` НЕ перезагружает. Работает как `reboot_now()` лаунчера (долгое X):
`sync; kill -TERM 1; sleep 4;` остановить `ar_wdt_service` (supervise `d`,`k`, `kill -9`),
`echo heartbeat > /dev/watchdog` → аппаратный watchdog перезагружает SoC.
Запускать только как `(setsid /usrdata/opt/xreboot.sh >/dev/null 2>&1 &)`.

---

## 2. Рецепт (что делает `dpgdc` в режиме OWNER)

Повторяет последовательность Pilot, снятую хуком (`gdchook`, см. §4):

1. **Затемнение линз (EC)** — сразу при старте: `/dev/ec`, ioctl `0x40026502` (левая) и
   `0x40026503` (правая), аргумент `uint8_t {duty, 1}`, duty 1..253. Уровень = `dimming=` из
   `/usrdata/xreal_launcher.conf` (по умолчанию 253 = MAX), переопределение `EC=n`.
   Тот же код, что `hw_set_ec()` в `xreal-launcher/src/hw.c`.
   Без этого после загрузки без Pilot линзы в случайном состоянии (левая тёмная, правая прозрачная —
   «одна чёрная, другая белая»). Это НЕ экран.
2. `dlopen("/lib/libdisplayservice.so")`, `AR_MPI_SYS_Init`.
3. `AR_MPI_SYS_MmzAlloc(&pa,&va,name,NULL,len)` для warp/mesh/weight, копирование `.bin` в MMZ.
4. `NRGdcInit` для eye 0 и 1 — шаблоны `tpl_init0/1` (69 байт) с подставленными phys:
   warp `+0x21`, mesh `+0x2d`, weight `+0x39` (u64).
5. `NRDisplayConfigService({4, 0x280, 1})` (как Pilot).
6. `NRDisplaySetCallback(vo_cb, NULL, NULL, 1)` — callback VO (хранится в ctx+0x11b8).
7. Прогрев: по 2 вызова `NRGdcProcess` на глаз с чёрным DummyYUV 64×36 в MMZ
   (YUV420P: Y 64×36 @0, U @2304, V @2880, страйды 64/32/32), `+0x85 = 0`.
8. `NRDisplaySetPipelineInfo(struct)` — перезапускает VO на **120 Гц**
   («update vo config 1920x1080@120 … resume gdc0/gdc1»). Структура (0xa0+ байт, остальное 0):
   `+0x40 = 4`, `+0x44 = 1`, с `+0x80`: `01 02 00 00 00 01 00 00 00 00 00 00 00 80 02 00 00 01 00 00`.
9. `NRDisplaySetScreenEnableBsp(1)`, Duty 26, `NRDisplaySetLuminanceValue(500)` (`LUM=`).
10. Главный цикл: `NRDpGetFrame(tmo)` → публикуется новейший кадр (phys Y/U/V), освобождение кадров
    с задержкой `HOLD=3`. **`vo_cb`** на событии начала кадра своего глаза вызывает
    `NRGdcProcess(proc[eye], 0)` с phys нового кадра.

### Шаблон `NRGdcProcessParam` (241 байт, `tpl_proc0/1`)
`+0x0c` w,h, `+0x14..` страйды, `+0x44/+0x48/+0x4c` u32 phys Y/U/V, `+0x84` update flag,
**`+0x85` warp_mode**, `+0x89` гомография 9×float, `+0xb9` mesh phys (u64), `+0xed..` фон.

### Callback VO: `cb(is_vo0, event, info, 32)`
- VO0 (eye 0 → hw gdc1): event 4 (IRQ бит 6), 1 раз на кадр.
- VO1 (eye 1 → hw gdc0): event 1 (бит 5) 1 раз на кадр + event 2 (бит 0) 8 раз на кадр (строчные блоки).

---

## 3. Две ошибки, которые давали чёрный экран / двоение

1. **`+0x85` должен быть 0 (warp-table mode).** У шаблона прогрева Pilot `+0x85 = 1` — режим
   гомографии с вырожденной матрицей → чёрное. Нашли сравнением регистров GDC (см. §5).
2. **`CBEV1=1` обязателен.** Если подавать кадр для VO1 на всех 8 строчных событиях (event 2),
   источник меняется посреди развёртки → «фантомный второй курсор / второе окно».
   Только события начала кадра (VO0 ev 4, VO1 ev 1) → чисто.

---

## 4. Как снималось поведение Pilot (gdchook)

`frameprobe/gdchook.c` → `/usrdata/opt/lib/libgdchook.so`, LD_PRELOAD на Pilot.
Перехватывает `dlsym` через `dlvsym(RTLD_NEXT,"dlsym","GLIBC_2.17")`, оборачивает NR*-функции
(обёртки пробрасывают все 8 регистров — 4-аргументная ломала 5-аргументный `NRMmzAlloc`),
логирует в `/usrdata/opt/var/gdchook.log`, конструктор перенаправляет stdout Pilot в
`/usrdata/opt/var/pilot_stdout.log` (там богатые логи [Flinger]/[Dove]).
Включение: строка в `/etc/services/pilot/run.before-player-disable` (оригинал в
`/usrdata/opt/var/pilot_run.orig`), активна только при наличии `/usrdata/opt/var/gdchook.on`:
```
[ -e /usrdata/opt/var/gdchook.on ] && [ -f /usrdata/opt/lib/libgdchook.so ] && exec env LD_PRELOAD=/usrdata/opt/lib/libgdchook.so /usrdata/pilot/bin/pilot
```
Не логировать каждый кадр (`NRDpResizeFrame`) — Pilot тормозил и очки перезагружались.
Копии логов: `frameprobe/gdc/gdchook.log`, `frameprobe/gdc/pilot_stdout.log`.

Последовательность Pilot: `NRVsyncSetCallback`, `NRDpSetCallback`, `NRDisplayGetCurrentResolution`,
`NRMmzAlloc`×N → `NRGdcInit`×2 → `ConfigService({4,0x280,1})` → `SetCallback` → прогрев Dummy 64×36
→ `StartOSDRender(0,0x23c,0x116,0x3c0)`/`(1,0x1a6,0x106,0x3c0)` → `NRDpGetCurrentResolutionBsp` →
`SetPipelineInfo` → `SetScreenEnableBsp(1)`, Luminance 500, Duty 26, ColorTemperature(0,-42,-44)/(1,-32,-39),
Gamma 1 → покадрово `NRDpGetFrame(3000)` → `NRDpResizeFrame(1760,992)` (IPC cmd 39) → `NRGdcProcess`×2.
Pilot **никогда** не вызывает `NRDpSetDataInterruptEnable(1)`.

Таблицы GDC сняты `frameprobe/gdcdump.c` (`ar_hal_sys_mmap_cache(pa,sz)` по phys из хука).
Они статичны; weight0 == weight1.

---

## 5. Регистры GDC (для отладки и 3DoF)

Flinger мапит `/dev/mem` phys `0x08800000`, 1 МБ (`libnr_flinger.so` @0xe4db0), блоки
`+0x20000/+0x30000/+0x40000/+0x50000`. «GdcDirectConfigure», «CallbackHandlePattern
total_block_count:34 total_callbacks:8», «SetLowDelayConfig buffer_mode:2 … lines64_enable:1».
`frameprobe/regdump.c` — read-only снимок (SIGBUS-safe; 0x08820000 и 0x08840000 частично нечитаемы).
Очередь заданий GDC `0x08830000` (и `0x08850000`), шаг записи 0x100:
`+0x00` размер входа (w<<16|h), `+0x04/+0x0c/+0x14` phys Y/U/V, `+0x50` mesh phys,
`+0x60` бит0 = режим гомографии, `+0x64` warp phys, `+0x74..+0x94` матрица 3×3 float.

---

## 6. Что НЕ работало (не повторять)

- Дописывать к оставшейся от Pilot цепочке: просто Process → чёрное; `RESET1` → DisableLineBuffer
  0x800f8108; `VOFLAG` (форс флага VO) → падение `mpp_service.app`; `DOB`/Config → `mpp_service` убит.
- `ConfigService({4,1,0})` + `NRDpSetDataInterruptEnable(1)` без `NRGdcInit` → **зависание SoC,
  watchdog-ресет** через 2–4 с.
- Плохие вызовы GDC/VO валят `mpp_service.app` (CUSE RPC); клиенты зависают в `request_wait_answer`
  (зомби, D-state) → только перезагрузка.
- `dpview` без `KEEPGDC` останавливает GDC.

---

## 7. Не сделано

- 3DoF (гомография по позе головы через `+0x85=1` + `+0x89` матрица, либо перегенерация mesh).
- Горячее переподключение DP / смена разрешения; `NRDpResizeFrame`.
- Встраивание в лаунчер (загрузка без Pilot, автозапуск `dpgdc`, датчик надевания).
- Нормальная загрузка: убедиться, что `/etc/services/pilot/down` удалён, `gdchook.on` отсутствует.

---

## 8. 3DoF: как это устроено у Pilot (исследование 2026-12-07)

### Таблица warp = покадровые гомографии по блокам строк
`warp0/1.bin` (86016 байт) — не сетка, а массив матриц 3×3 float (36 байт):
35 строк-блоков × 61 одинаковая матрица (тайлы по ширине), дальше служебный хвост
(244 + отдельные записи). Матрица на блок ≈ `[0.26 0 -35; 0 0.257 -13.7; 0 0 0.25]`
(eye1: `-26.4 / -9.7`), в разных блоках чуть отличается — это поза головы, «поздняя
подстройка» по строкам (low-delay, 34 блока на кадр). Pilot держит по два буфера
(`warp0`/`warp0_b`, `mesh0`/`mesh0_b`) — двойная буферизация при пересчёте.
Регистр очереди GDC `+0x64` = phys текущей таблицы warp.
**Вывод:** 3DoF у Pilot = Flinger пересчитывает эти гомографии по позе из Perception
и подменяет буфер warp. Дисторсия (mesh) отдельно и статична.

### Аппаратный режим гомографии (`proc +0x85 = 1`, матрица `+0x89`)
- Единичная матрица `[1 0 0;0 1 0;0 0 1]` → картинка как обычно (проверено).
- Сдвиг `m02 = 200` → матрица доходит до регистров (`+0x7c = 0x43480000`), но картинка
  НЕ меняется (без флага обновления).
- С флагом `+0x84 = 1` на каждом кадре → чёрное/мусор. Этот путь не годится.
- `dpgdc` умеет менять режим/матрицу на лету: файл `/tmp/gdc_h`,
  строки `eye mode m00..m22 [upd]` (eye -1 = оба), опрос 10 Гц.

### Плагины Pilot и реестр интерфейсов
Все плагины экспортируют только `NRPluginLoad(registry)`/`NRPluginUnload`. Список плагинов
зашит в pilot (не в конфиге). `registry[0]` = `GetInterface(guid16*, size_t *size_out)`
→ возвращает указатель на таблицу функций. **Все интерфейсы предоставляет сам
`pilot` (брокер)**; плагины не вызывают друг друга напрямую.
Перехват: `gdchook.c` подменяет `registry[0]` на месте (копия реестра ломала Pilot),
включается файлом `/usrdata/opt/var/plughook.on` (вместе с `gdchook.on`).
Полный лог: `frameprobe/gdc/plugin_registry.log` (GUID, кто запрашивал, таблицы).

`libnr_perception.so` запрашивает у хоста 17 GUID (размер таблицы, байт):
`6cf29e17…`(208, нужен всем — вероятно лог/ядро), `b54d0bbc…`(624), `775c04af…`(120),
`a29e2bb8…`(72), `0046ab06…`(48), `214cdf45…`(48), `fe44404c…`(48), `1b4f1581…`(40),
`414b794f…`(32), `524640ea…`(32), `a3434554…`(24), `184f1157…`(16), `c6414659…`(16),
`6248e383…`(8); не найдены хостом (0): `5f4b32dc…`, `774ad35a…`, `f646748b…`.
Pilot RSS ≈ 100 МБ, свободно ≈ 30 МБ.

### План (чтобы использовать штатный алгоритм, не писать свой)
1. Свой мини-хост: загрузить `libnr_perception.so`, отдать ему `GetInterface` с таблицами-
   заглушками (каждая функция логирует «интерфейс/индекс» и возвращает 0), посмотреть,
   что реально вызывается для режима 3DoF, и реализовать только это (конфиг, данные IMU
   из `libimu.so`, приём позы).
2. Снять у Pilot (в режиме 3DoF) смену таблицы warp по кадрам и вывести формулу
   «поза → гомографии блоков» (Flinger), либо так же поднять `libnr_flinger` в мини-хосте.

### Пути данных 3DoF внутри Pilot (снято 2026-12-07, лог: frameprobe/gdc/plugin_registry.log, scratchpad proxy*.log)
Хук: `gdchook.c` + `proxy.inc` (ассемблерный трамплин сохраняет x0-x8, q0-q7; флаги
`/usrdata/opt/var/{gdchook,plughook,proxy,heapscan,posefind}.on`). Прокси на Flinger и heapscan роняют Pilot — не включать.

**Вход IMU (хост → слежение), ≈1 кГц:** слежение регистрирует callback через хост-интерфейс
`a3434554.0(ctx, desc8, ...)` (desc = один указатель, `perception+0xa8240`). Хост вызывает
`cb(obj, channel=2, NRImuData*, 0x80)`. `NRImuData` (128 байт):
`+0x00 u64 t_ns, +0x08 u64 t_ns, +0x10 u64 счётчик, +0x18 u32 маска (0x0b = gyro|acc|temp; бит0 gyro, бит1 acc),
+0x1c float gyro[3] рад/с, +0x28 float acc[3] м/с², +0x34 float mag[3] (-3200 = нет), +0x40 float temp °C,
+0x44.. служебное`. Проверка размера в слежении @0x1b8f00 (`data_size != sizeof(NRImuData)`).

**Выход позы (Flinger → хост → слежение), ≈4 кГц (34 блока × 120 Гц):** Flinger вызывает хост
`4e405f1a.13(obj, type=3, t_ns, 1, out*)` = GetDevicePose. Хост (`pilot` 0x4cd858 → 0x5185d8) ищет
поставщика в реестре (`0x503710(singleton 0x4584f8(), id=[0x463fb8()+type*8+0x108], GUID из 0xcef5f0
= 50498b3d7f70e7279728056f561a6e97)`) и вызывает `[prov+8]` = **`libnr_perception.so+0xa0b58`**
с `(ctx = 0x50c1a0(prov), out_buf, t_ns, flag)`. Это первая функция 7-функционального дескриптора (56 байт),
который слежение регистрирует вызовом `c6414659.0(ctx, desc56, ...)`
(остальные: +0xa7c90, a7ac8, a7938, a77a8, a7618, a7488). Тип 3 и 6 дают одного поставщика.
Буфер ответа (копируется хостом @0x518674): `+0x00 float pos[3], +0x0c float quat[4], +0x1c u64, +0x24 u32,
+0x28/+0x38/+0x48 по 16 байт, +0x58 u64, +0x60 float[3]`.

**Остальные интерфейсы:** `214cdf45.0(obj, "e958c38a357e", table72, 72)` — регистрация 9 подплагинов
(fn0 = "Register", fn1/fn2 = старт/стоп с аргументами (2,1)); `214cdf45.1(ctx, name, len, ...)` — создание
компонента по имени (напр. "nr_perception_auto_brightness"); `fe44404c` — файлы
(`/usrdata/pilot_data/flinger_user_config.json`, `/usrdata/online_calibration/auto_trace_906.bin`);
`c6414659` — регистрация поставщика позы; `a3434554` — подписка на IMU.

**План мини-хоста:** загрузить `libnr_perception.so`, отдать `GetInterface` со своими таблицами;
сохранить дескрипторы из `c6414659.0` и `a3434554.0`; вызвать жизненный цикл подплагина 3DoF;
кормить IMU из `libimu.so` (перевод raw → NRImuData: град/с→рад/с, g→м/с², оси/калибровку снять
одновременным логом raw и NRImuData); позу брать вызовом `perception+0xa0b58(ctx, out, t_ns, 1)`.

## 9. 3DoF без Pilot — РАБОТАЕТ (2026-12-07)

Алгоритм — штатный `libnr_perception.so` (модуль `nr_perception_head_tracking_3dof`) с заводской
калибровкой очков; свой фильтр не пишем.

**Демон позы `phost`** (`phost/phost.c`, на очках `/usrdata/opt/phost/phost`):
`LIVE=1 POSED=1 /usrdata/opt/phost/phost 0 1`
- мини-хост плагинов: GETIF отдаёт заглушки; `NRPluginLoad` регистрирует 9 под-плагинов
  (`214cdf45.0`); всем `fn0(ctx)`, `fn1/fn2(ctx,0,2,1,0)` только плагину 1 (3dof);
- ключ к инициализации — core `6cf29e17.3/.5/.18` возвращают (ptr,len) JSON:
  калибровка (197 КБ) / `flinger_user_config` / device config — файлы `calib.json`, `user.json`,
  `device.json` рядом с phost (сняты с Pilot перехватом `dump_blobs`); коды возврата как у Pilot
  (`.2/.14/.17/.8` → 4);
- IMU: `libimu` `NRImuSetCallback` **потом** `NRImuStart` (в режиме без Pilot libimu сама
  поднимает IIO, 1 кГц); пакет BSP → NRImuData: град/с→рад/с, g→м/с², T=raw/128+25,
  оси (x,y,z)_Pilot = (−x, z, y)_raw; кормить только подписчика плагина 1;
- поза: `c6414659` desc `fn0(ctx,out,t_ns,1)` → pos[3] + quat xyzw; голова: X вправо, Y вперёд, Z вверх;
- пишет 1 кГц в `/dev/shm/xreal_pose` (`xreal_pose.h`, seqlock) — общий источник для плеера/оболочек.

**Вывод в `dpgdc`**: GDC читает таблицу `warp` (35×61 матриц 3×3, дисплей→источник) из нашей
MMZ **каждый кадр** — правка памяти видна сразу (проверено `wpoke`); перспективные члены дают
«масштаб», поэтому используется аффинная T: сдвиг центра + (опц.) крен, `H' = T·H` для всех матриц,
250 Гц. f = 1101,5 px.
- режим следования (как «режим следования» в оригинале): опорная поза плавно (slerp, τ) догоняет
  текущую; крен выключен (давал «качку»); опора берётся после 3000 пакетов (фильтр выровнялся);
- настройки в `/usrdata/xreal_launcher.conf`, перечитываются на лету: `follow_mode=0|1`
  (0 = закреплено в пространстве), `follow_tau=1.2` (сек., пользователю понравилось 1,2);
- отладка на лету: `/tmp/gdc_w` = `dx dy zoom f sx sy sz conv tau` (zoom — аппаратный масштаб),
  `touch /tmp/pose_recenter`.
- запуск: `frameprobe/restart_pilotfree.sh` (перезагрузка без Pilot + dpgdc + phost).

Дальше: плавнее (2-й порядок / мёртвая зона как у Pilot `follow_rotation_degree_threshold 5`),
настройка в UI лаунчера, перенос в плеер/оболочки через `/dev/shm/xreal_pose`, источник
calib.json на устройстве (сейчас копия с Pilot).
