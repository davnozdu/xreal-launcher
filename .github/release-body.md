## XREAL Launcher 0.2.1

- Запускает MiniPlay в режиме видео по USB. Звук воспроизводит Android через выбранный аудиовыход.
- При выводе звука на очки `audiod.sh` и `audq` автоматически включают USB‑аудиотракт.
- В архивах `xreal-device-scripts-v0.2.1` находятся установщики для macOS, Linux и Windows. Они загружают и устанавливают `xreal_launcher`, `audq` и `xreal_miniplay`. Для скачивания MiniPlay войдите в GitHub через `gh auth login` с аккаунта, у которого есть доступ к репозиторию.

Для USB‑стриминга используйте [XREAL MiniPlay v0.2.1](https://github.com/davnozdu/xreal-one-pro-player/releases/tag/v0.2.1) и [XREAL Stream v0.2.1](https://github.com/davnozdu/xreal-android-companion/releases/tag/v0.2.1). Версию можно зафиксировать через `--tag v0.2.1` на macOS и Linux или `-Tag v0.2.1` в PowerShell.

Бинарники собраны для XREAL One Pro (ARM64). Контрольные суммы бинарников и архивов указаны в `SHA256SUMS.txt`.
