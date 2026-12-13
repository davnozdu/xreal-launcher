## XREAL Launcher 0.6.1

- Прямой поток PCM для XREAL One Pro через xreal_audiod и xreal_audio_shim.so. Сэмплы передаются через сокет, для штатного API используется анонимный memfd с заголовком WAV.
- Для этой версии нужны оба аудиокомпонента и загрузка библиотеки при старте audio_service. Проверенная версия audio_service имеет MD5 0af86b9930f9080a9f0701d09ef2b81b.
- С MiniPlay 0.4.3 используйте audio-latency-ms 140. Потребуется полная перезагрузка очков. Подробности в docs/direct-pcm.md.
