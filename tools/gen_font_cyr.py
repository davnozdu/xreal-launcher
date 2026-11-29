#!/usr/bin/env python3
"""Генерирует src/font8x8_cyr.h из GNU Unifont (.hex).

Глифы кириллицы в Unifont — 16x16; скрипт обрезает их по краям и приводит к 8x8,
чтобы метрики совпадали с font8x8_basic (лаунчер рисует текст клетками 8x8).

    curl -sLO https://unifoundry.com/pub/unifont/unifont-16.0.04/font-builds/unifont-16.0.04.hex.gz
    gunzip unifont-16.0.04.hex.gz
    python3 tools/gen_font_cyr.py unifont-16.0.04.hex > src/font8x8_cyr.h
"""
import sys

FIRST, LAST = 0x400, 0x45F


def bits(data):
    rows = [data[i * 2:(i + 1) * 2] for i in range(len(data) // 2)]
    width = len(rows[0]) * 4
    return [[(int(r, 16) >> (width - 1 - x)) & 1 for x in range(width)] for r in rows]


def trim(g):
    ys = [y for y in range(len(g)) if any(g[y])]
    if not ys:
        return [[0]]
    xs = [x for x in range(len(g[0])) if any(g[y][x] for y in ys)]
    return [row[min(xs):max(xs) + 1] for row in g[min(ys):max(ys) + 1]]


def to8(g):
    th, tw = len(g), len(g[0])
    out = []
    for y in range(8):
        row = 0
        for x in range(8):
            y0, y1 = y * th // 8, max(y * th // 8 + 1, (y + 1) * th // 8)
            x0, x1 = x * tw // 8, max(x * tw // 8 + 1, (x + 1) * tw // 8)
            cells = [g[yy][xx] for yy in range(y0, min(y1, th)) for xx in range(x0, min(x1, tw))]
            if sum(cells) * 2 >= len(cells):
                row |= 1 << (7 - x)
        out.append(row)
    return out


def main():
    glyphs = {}
    for line in open(sys.argv[1], encoding="utf-8"):
        if ":" not in line:
            continue
        cp, data = line.split(":", 1)
        try:
            c = int(cp, 16)
        except ValueError:
            continue
        if FIRST <= c <= LAST:
            glyphs[c] = data.strip()

    print("/* Кириллица U+0400..U+045F, 8x8. Сгенерировано из GNU Unifont")
    print(" * (GNU GPLv2+ с исключением для шрифтов): глиф 16x16 обрезан по краям и приведён")
    print(" * к 8x8, чтобы метрики совпадали с font8x8_basic. Пересобрать:")
    print(" * tools/gen_font_cyr.py <unifont.hex> */")
    print("#ifndef XREAL_FONT8X8_CYR_H")
    print("#define XREAL_FONT8X8_CYR_H")
    print()
    print("#define FONT8X8_CYR_FIRST 0x0400u")
    print("#define FONT8X8_CYR_LAST  0x045Fu")
    print()
    print("static const unsigned char font8x8_cyr[FONT8X8_CYR_LAST - FONT8X8_CYR_FIRST + 1][8] = {")
    for cp in range(FIRST, LAST + 1):
        data = glyphs.get(cp)
        rows = to8(trim(bits(data))) if data else [0] * 8
        print("    { " + ", ".join(f"0x{b:02x}" for b in rows) + " },")
    print("};")
    print()
    print("#endif")


if __name__ == "__main__":
    main()
