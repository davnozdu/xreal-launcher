# DP-хост без Pilot + общий компоновщик: где остановились (2026-12-07)

## Готово и проверено на очках
- **Режим без Pilot** (`pilot_autostart=0`). Флаг `/etc/services/pilot/down` теперь **постоянный**. Его ставит и снимает переключатель Pilot Autostart в Settings (`hw.c`), а при загрузке сверяет `S47-dp`.
- **`S47-dp`** (`xreal-launcher/device/opt/init.d`):
  - на uptime ≥ 6 с запускает `dpgdc` (OWNER=1 CBMODE=1 CBEV1=1 HOLD=3 TMO=500 SECS=0);
  - начальное состояние DP0=on|off берётся из `dp_at_boot`.
- **`dpgdc`** (`frameprobe/dpgdc.c`, копия в `xreal-launcher/dp/dpgdc.c`):
  - `/tmp/dp.mode` on|off: пауза (чёрный dummy-кадр, кадры DP отпущены, dpisp выключен);
  - автовосстановление dpisp после 4 неудачных get подряд (застревает, когда выходит другой клиент `libdisplayservice`);
  - дистанция `dp_distance_cm` даёт аппаратный zoom GDC (4 м = 1.0) и стерео-параллакс;
  - `follow_mode=0` останавливает `phost`, IMU никто не опрашивает (физическое отключение датчиков не проверялось); `follow_mode=1` запускает `phost` (`/usrdata/opt/phost/phost`, `LIVE=1 POSED=1`);
  - сторож IMU: если в shm 1.5 с нет новых пакетов, `phost` перезапускается;
  - **источник «кадр приложения»**: `/dev/shm/xreal_frame` (`xreal_frame.h`, seqlock: pid, active, w/h, strides, pa_y/u/v, fmt). Опрос каждые 4 мс. Пока кадр приложения на экране, DP его не перебивает. Если процесс умер или active=0, показывается dummy.
- **Лаунчер** (`xreal-launcher`, ветка `dp-mode`):
  - первый пункт меню **Enter to DP**; 3×X открывает меню; меню снова закрывается 2×ALT;
  - DP на паузе, пока открыто меню или запущено приложение;
  - «+»/«−» вне меню регулируют громкость (сам не проверял);
  - Settings: DP at Boot, Head Follow, Follow Smooth (`follow_tau` 0.3–3.0), Screen Distance (`dp_distance_cm` 200–1000);
  - **меню идёт через компоновщик** (`osd.c`, `osd_use_compositor`): рисование в RAM RGB565, на present конвертация в YUV420P full range, 3 буфера MMZ по 3 МБ. Это меньше, чем 3×4 МБ у OSD. Всё освобождается в `osd_close`: сначала active=0, пауза 60 мс, потом free. Пользователь подтвердил: меню следует за головой, цвета нормальные. Выключатель: файл `/usrdata/opt/var/no_compositor`.
- **`sensors-follow.sh`** не трогает датчики, пока работает `phost` (раньше выключал их при открытом меню).
- **Комбинации кнопок** (X X ALT и «+» вместе с «−») пользователь отверг: X в AirMouse работает как клик, «+−» неудобно.

## Завершено (2026-12-07, продолжение)
1. **Причина с `fmtprobe` и форматы GDC:** дизассемблер `do_gdc_process` в `libdisplayservice.so` показал, что `pixel_format` читается из `+0x04` (а не `+0x08`), а GDC аппаратно принимает только planar-форматы (`YUV420P` / `RGB888 planar`), а не packed `RGB565`/`ARGB8888`.
2. **Общий LD_PRELOAD-шим `libxrealcomp.so`** (`xreal-launcher/dp/libxrealcomp.c`, на очках `/usrdata/opt/lib/libxrealcomp.so`):
   - перехватывает `dlsym` (`dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17")`) — необходимо, т.к. все приложения грузят `libdisplayservice.so` через `dlopen`/`dlsym`;
   - перехватывает `AR_MPI_VB_CreatePool` / `DestroyPool` и `get_osd_vb_frame` / `put_osd_vb_frame` — приложения рисуют в обычную RAM (`0 МБ MMZ` на OSD-буферы);
   - глушит OSD-слои `1`/`17` (`enable_osd_vo_layer`, `AR_MPI_VO_*`), чтобы OSD не перекрывал GDC;
   - в `send_frame_to_osd(0, frame)` (игнорируя `eye != 0`) делает NEON-конвертацию `RGB565`/`BGRA8888` → `YUV420P` (BT.601 full range) в 3 MMZ-буфера (`3 × 3.04 МБ = 9.1 МБ`) и публикует в `/dev/shm/xreal_frame`;
   - также перехватывает `NRDisplayConfigService` и `NRDisplayDraw` для быстрого `--yuv` пути в `xreal_miniplay`;
   - перехватывает `setenv("LD_PRELOAD", ...)`, чтобы дочерние запуски плеера из `xreal_filemanager` / `xreal_plex` (которые выставляют `LD_PRELOAD` для ffmpeg60) не теряли `libxrealcomp.so`.
3. **Лаунчер (`xreal-launcher/src/main.c`):**
   - `launch_app` теперь корректно разбирает несколько `KEY=VAL` в `a->env` и в режиме компоновщика добавляет `/usrdata/opt/lib/libxrealcomp.so` в `LD_PRELOAD` для всех приложений (кроме `airmouse`) и `run_portal_action`.
4. **Память MMZ и 1080p аппаратный декодер (`frameprobe/dpgdc.c`, `xreal-launcher/dp/dpgdc.c`):**
   - при уходе DP в паузу (`/tmp/dp.mode = off`) `dpgdc` после `irq(0)` сам освобождает VB pool 6 (`+25 МБ MMZ`, свободно `69.5 МБ` с меню и `78.5 МБ` без меню); при возврате DP (`on`) восстанавливает pool 6 (`recreated as 6`) перед `irq(1)`. Проверено после чистой перезагрузки и цикла `off → on → off` (`DP get 24, 0 failed`, CPU idle 81%, ошибок в `dmesg` нет).
   - проверено аппаратное декодирование `/usrdata/t1080.mp4` на `xreal_miniplay`:
     - `--hwdecode` (RGB565 → NEON YUV): `Hardware H.264 decoder ready: 1920x1080 at 30 fps`, `121 frames, dropped 0`, `decode 0.02 ms, prepare 12.13 ms, submit 20.89 ms`;
     - `--yuv --hwdecode` (native YUV → `NRDisplayDraw`): `120 frames, dropped 0`, `decode 0.04 ms, prepare 6.24 ms, submit 4.19 ms` (итого ~10.5 мс даже на 504 МГц).
5. **Звук:** `xreal_audiod` и `audio_service` работают вместе, `xreal_miniplay` подключается к `xreal_audiod` без ошибок (проверить ушами при просмотре фильма с подключённым DP).
6. **AirMouse (`xreal-launcher/src/xrealmouse.c`):**
   - если `/dev/shm/xreal_pose` активен (`phost` работает), `xrealmouse` берёт вращение прямо из `xreal_pose` и не вызывает `NRImuStart`/`NRImuStop`/`iio_sensors`, не сбивая 3DoF-фильтр `phost`; при отсутствии `phost` сохраняется прежний путь через `libimu.so`;
   - при запуске AirMouse из меню лаунчер сразу закрывает меню и включает DP (`g_dp_on=1`), без чёрного экрана.
7. **Режим якоря (`ANCHOR`) и оптимизация 3DoF (единый конвейер для `FOLLOW` и `ANCHOR`):**
   - **Settings → 3DoF Mode** (`xreal-launcher/src/hw.c`): 3 режима `OFF` (0) → `FOLLOW` (1) → `ANCHOR` (2); шаг **Screen Distance** уменьшен до **10 см**;
   - **центровка (Recenter):** короткое нажатие **ALT** вне меню (кроме AirMouse) или удержание **X** 1–3 с; **автоцентровка** при надевании очков (`hw_proximity_tick`), при переключении в `ANCHOR`, и плавный переезд (~0.6 с), если в `ANCHOR` отвернуться >45° и держать голову спокойно ~2.2 с; защита от переворота экрана за спиной (`w0 < 0.15`);
   - **Vsync-locked 120 Гц + NEON + 4-буферное кольцо `warp` в кэшированной MMZ** (`frameprobe/dpgdc.c`): поза читается прямо в `vo_cb` на 120 Гц Vsync, `warp[e][0..3]` выделены через `AR_MPI_SYS_MmzAlloc_Cached` + `MmzFlushCache` и атомарно переключаются через `g_stGdcParam[eye] + 0xf4` (подтверждено по регистру GDC `+0x64` через `regdump`: волны/tearing исчезли на 60 и 120 Гц DP), точное оптическое фокусное расстояние `g_f = 2486`, заводское упреждение `PRED_MS=12` в `phost` (убрало троение при резких поворотах), убран спам в `/usrdata/opt/var/dpgdc.log`. Итог по замерам на очках: **`120.0 fps` DP, `gdc0:120, gdc1:120, cberr 0`, 69/78 МБ свободной MMZ**.

## Состояние очков / бэкапы
- На очках:
  - флаг `/etc/services/pilot/down` стоит;
  - конфиг: `pilot_autostart=0`, `dp_at_boot` выставлен в Settings;
  - бэкапы: `xreal_launcher.bak-predp` и `.bak-precomp`, `dpgdc.bak-precomp`, `/usrdata/opt/var/launcher_conf.bak-predp`.
- Вернуть Pilot: Settings → Pilot Autostart ON (снимает флаг) и полная перезагрузка (`xreboot.sh`). Pilot отдельно никогда не перезапускать.
- Сборка для теста: `zig cc -target aarch64-linux-gnu.2.17 …` (команды в истории). Финальные BIN собирает CI.
- `sensors-follow.sh` на очках перед заменой отличался от репозитория, бэкапа нет.
