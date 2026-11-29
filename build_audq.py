#!/usr/bin/env python3
"""Build audq — клиент к IPC-сервису звука очков (XREAL One / One Pro).

audq дёргает NRAudio* из /lib/libaudio.so на самих очках: включает усилитель
smartPA, когда хост не отдаёт DP-видео (режим обычной USB-гарнитуры).

Линкуется без libc: свой _start, только syscall. Вместо вендорской библиотеки
на этапе линковки подставляется сгенерированная заглушка с soname libaudio.so,
поэтому в DT_NEEDED попадает просто `libaudio.so` — на устройстве он берётся
из /lib, копировать вендорский .so в репозиторий не нужно.
"""
import argparse
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent

# Всё, что audq берёт из libaudio.so. Заглушка нужна только для линковки.
SYMBOLS = [
    'NRAudioCreateIpcClient',
    'NRAudioGetCurrentMode', 'NRAudioGetDefaultMode', 'NRAudioGetPickMode',
    'NRAudioGetAlgorithm', 'NRAudioGetError',
    'NRAudioGetPAEnable', 'NRAudioGetPAForceSilent', 'NRAudioGetPAForceSound',
    'NRAudioGetHostForceSilent', 'NRAudioGetVolumePercentage',
    'NRAudioGetVolumeThousandth', 'NRAudioGetDpVolumnValue',
    'NRAudioSetCurrentMode', 'NRAudioSetDefaultMode',
    'NRAudioSetPAEnable', 'NRAudioSetPAForceSilent', 'NRAudioSetPAForceSound',
    'NRAudioSetVolumePercentage', 'NRAudioSetHostForceSilent',
    'NRAudioPlayWavFile',
]


def make_stub(clang: str, out_dir: Path) -> Path:
    src = out_dir / 'libaudio_stub.c'
    src.write_text(''.join(f'void {s}(void) {{}}\n' for s in SYMBOLS))
    so = out_dir / 'libaudio.so'
    subprocess.run([
        clang, '--target=aarch64-linux-gnu', '-shared', '-nostdlib', '-fPIC',
        '-fno-builtin', '-w', '-fuse-ld=lld', str(src),
        '-Wl,-soname,libaudio.so', '-o', str(so),
    ], check=True)
    return so


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--clang', default='clang')
    p.add_argument('--output', type=Path)
    args = p.parse_args()
    output = args.output or ROOT / 'dist/audq'
    output.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory() as td:
        stubs = Path(td)
        make_stub(args.clang, stubs)
        subprocess.run([
            args.clang, '--target=aarch64-linux-gnu', '-O1', '-ffreestanding',
            '-fno-builtin', '-fno-stack-protector', '-nostdlib', '-fuse-ld=lld',
            '-Wl,-e,_start', '-Wl,-dynamic-linker,/lib/ld-linux-aarch64.so.1',
            '-Wl,--allow-shlib-undefined',
            str(ROOT / 'src/audio/audq.c'),
            '-L', str(stubs), '-l:libaudio.so',
            '-o', str(output),
        ], check=True)
    print(f'Built {output} ({output.stat().st_size} bytes)')


if __name__ == '__main__':
    main()
