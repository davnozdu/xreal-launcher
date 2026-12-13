# Прямой PCM на XREAL One Pro

Сборка через python3 build.py --target audiod создаёт xreal_audiod и xreal_audio_shim.so. Проверено на audio_service с MD5 0af86b9930f9080a9f0701d09ef2b81b. На других прошивках адреса вызовов C++ могут отличаться. Не устанавливайте эту пару без проверки версии.

На очках с уже настроенным непрерывным звуком сохраните копии /usrdata/opt/bin/xreal_audiod, /usrdata/opt/lib/xreal_audio_shim.so и /usrdata/opt/var/audio-latency-ms. Замените демон и библиотеку вместе через временные файлы и rename. Установите значение 140 в audio-latency-ms. В /etc/services/audio_service/run перед exec audio_service должен быть LD_PRELOAD=/usrdata/opt/lib/xreal_audio_shim.so с экспортом переменной. S60-audio-on запускает audiod.sh, который проверяет загрузку библиотеки. Перезагрузите очки полностью. Перезапуск только audio_service на тестовой прошивке приводил к EINVAL при повторной привязке /dev/ao. Для отката восстановите все три файла и перезагрузите очки.

Плеер передаёт стерео S32LE 48 кГц через /tmp/xreal-audiod.sock. Служба открывает /proc/PID/fd/N для разреженного memfd с заголовком WAV. Библиотека заменяет результат чтения PCM только для xr-pcm и только в нужной точке std::istream::read. Запросы по 23040 байт задают темп. Начальный запас 60 мс, очередь демона до 120 мс. Параметр 140 мс задаёт опережение декодера, он не измеряет рассинхронизацию. Когда плеер молчит, сервис продолжает получать тишину.

После загрузки проверьте /dev/ao и /memfd:xr-pcm в /proc/PID/fd процесса audio_service и /tmp/xreal-audiod.pull.sock. Для диагностики создайте /usrdata/opt/audiod.log.on перед запуском демона. Не оставляйте подробный журнал включённым постоянно.
