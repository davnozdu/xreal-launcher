#!/usr/bin/env python3
"""Пересобрать mpp_vb_config с уменьшенными VB-пулами.

Таблица пулов лежит в .data по VMA 0x4130e8, записи по 48 байт:
    [ pool_id (ядро пишет -1), blk_size, blk_cnt, 0, 0, 0 ]
`mpp_vb_config` при старте читает её, вызывает AR_MPI_VB_SetConfig + CreatePool
и занимает MMZ (медиазону) под кадры дисплея и декодера.

Использование:
    ./tune-vb-pools.py mpp_vb_config.orig mpp_vb_config.tuned [--plan 10.2=3,6.35=6]

ВАЖНО: после копирования на устройство обязательно `chmod 755` — иначе
бинарь не запустится и пулы не создадутся (дисплей не включит слои).
"""
import argparse
import struct
import sys

TABLE_VADDR = 0x4130e8
DATA_VADDR = 0x4130d8
STRIDE = 0x30
FIELD_SIZE = 8
FIELD_CNT = 16
ENTRIES = 8


def load(path):
    with open(path, "rb") as fh:
        return bytearray(fh.read())


def table_offset(blob):
    """Найти файловое смещение таблицы по program headers (vaddr -> offset)."""
    import struct as st

    e_phoff = st.unpack_from("<Q", blob, 0x20)[0]
    e_phentsize = st.unpack_from("<H", blob, 0x36)[0]
    e_phnum = st.unpack_from("<H", blob, 0x38)[0]
    for i in range(e_phnum):
        o = e_phoff + i * e_phentsize
        p_type, _, p_offset, p_vaddr, _, p_filesz, _, _ = st.unpack_from("<IIQQQQQQ", blob, o)
        if p_type == 1 and p_vaddr <= TABLE_VADDR < p_vaddr + p_filesz:
            return p_offset + (TABLE_VADDR - p_vaddr)
    raise SystemExit("таблица пулов не найдена в ELF")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("original")
    ap.add_argument("output")
    ap.add_argument("--plan", default="10.2=3,6.35=6",
                    help="размер_МБ=новое_число_блоков, через запятую")
    args = ap.parse_args()

    blob = load(args.original)
    off = table_offset(blob)
    plan = {}
    for item in args.plan.split(","):
        size_mb, cnt = item.split("=")
        plan[float(size_mb)] = int(cnt)

    freed = 0
    for i in range(ENTRIES):
        base = off + i * STRIDE
        size = struct.unpack_from("<Q", blob, base + FIELD_SIZE)[0]
        cnt = struct.unpack_from("<Q", blob, base + FIELD_CNT)[0]
        if not size or not cnt:
            continue
        key = round(size / 1048576, 2)
        print(f"pool{i}: {key:6.2f} МБ x {cnt:3d} = {size * cnt / 1048576:6.1f} МБ", end="")
        for want_mb, want_cnt in plan.items():
            if abs(key - want_mb) <= 0.06 and want_cnt < cnt:
                struct.pack_into("<Q", blob, base + FIELD_CNT, want_cnt)
                freed += (cnt - want_cnt) * size
                print(f"  -> {want_cnt} блоков (освобождается {(cnt - want_cnt) * size / 1048576:.1f} МБ)")
                break
        else:
            print()

    with open(args.output, "wb") as fh:
        fh.write(blob)
    print(f"\nитого освобождается ~{freed / 1048576:.0f} МБ MMZ")
    print("не забудь chmod 755 на устройстве")


if __name__ == "__main__":
    sys.exit(main())
