# VB-пулы (медиазона MMZ)

## Что это

`/usr/usrdata/bin/mpp_vb_config` при старте занимает медиазону (`/proc/media-mem`)
под кадры дисплея и декодера. Пять пулов на 150 МБ при 244 МБ ОЗУ — из-за них
1080p-декодеру не хватает памяти (`AR_ERR_VDEC_NOMEM`).

Таблица пулов зашита в бинарь, `.data` по VMA `0x4130e8`, записи по 48 байт:

```
[ pool_id (ядро пишет -1), blk_size, blk_cnt, 0, 0, 0 ]
```

Пул → блок → суммарный размер (до настройки):

| блок    | блоков | всего  |
|---------|--------|--------|
| 10.16 МБ | 5     | 50.8 МБ |
| 6.35 МБ  | 10    | 63.5 МБ |
| 4.90 МБ  | 5     | 24.5 МБ |
| 2.11 МБ  | 4     | 8.4 МБ  |
| 0.38 МБ  | 7     | 2.6 МБ  |

## Настройка

```sh
# на Mac, из корня репозитория
scp root@169.254.1.1:/usr/usrdata/bin/mpp_vb_config ./mpp_vb_config.orig
python3 tools/tune-vb-pools.py mpp_vb_config.orig mpp_vb_config.tuned --plan 10.2=3,6.35=6
scp mpp_vb_config.tuned root@169.254.1.1:/usrdata/opt/tune/
```

На очках:

```sh
cp /usrdata/opt/tune/mpp_vb_config.tuned /usr/usrdata/bin/mpp_vb_config
chmod 755 /usr/usrdata/bin/mpp_vb_config   # без этого бинарь не запустится!
sync
kill -TERM 1                                # штатного reboot в busybox нет
```

## Откат

```sh
/usrdata/opt/bin/vb-rollback.sh    # копирует оригинал, chmod 755, перезагрузка
```

Оригинал лежит в `/usrdata/opt/tune/mpp_vb_config.orig`.

## Результат (проверено)

- MMZ: занято 168 → 115 МБ, свободно 40 → 93 МБ.
- Портал рисуется корректно (снимок `--shot portal` без артефактов).
- `AR_ERR_VDEC_NOMEM` на 1080p исчез — декодер создаёт буферы
  (`create bufsize: 2073600 3133440`), но кадры не отдаёт:
  `u32CmdQueueDepth: 1`, процесс спит. Упор переехал с памяти на выдачу кадров.

## Грабли

- `cp` сбрасывает бит исполнения → `Cannot enable OLED layer 0`, пулов нет,
  MMZ подозрительно пустая (~59 МБ занято). Всегда `chmod 755`.
- В busybox нет `reboot`; перезагрузка — `kill -TERM 1` (после `sync` дважды).
- Срез пула слоёв (4.9 МБ) ломает вывод на глаза: слой не получает блок.
