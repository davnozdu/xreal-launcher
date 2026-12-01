## XREAL Launcher 0.3.0

- Режим трансляции приложений: телефон запускает плеер командой `START … LIVE`, и плеер показывает живой поток с телефона (нужны XREAL Stream 0.4.1 и MiniPlay 0.3.0).
- Пока идёт трансляция, лаунчер не реагирует на серии нажатий на дужку. Раньше шесть быстрых нажатий во время работы AirMouse перезагружали очки, а пять запускали отдельный демон AirMouse, который перехватывал кнопки у плеера.

Для USB‑стриминга используйте [XREAL MiniPlay v0.3.0](https://github.com/davnozdu/xreal-one-pro-player/releases/tag/v0.3.0) и [XREAL Stream v0.4.1](https://github.com/davnozdu/xreal-android-companion/releases/tag/v0.4.1). Версию можно зафиксировать через `--tag v0.3.0` на macOS и Linux или `-Tag v0.3.0` в PowerShell.

Бинарники собраны для XREAL One Pro (ARM64). Контрольные суммы бинарников и архивов указаны в `SHA256SUMS.txt`.
