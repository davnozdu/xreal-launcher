#!/usr/bin/env python3
"""Cross-builder for xreal_launcher targeting XREAL One Pro (aarch64 glibc 2.25).

Only libc and libdl are needed: the launcher draws through the firmware's own
libdisplayservice.so (dlopen) and never links FFmpeg. The linker sees generated
stubs instead of the target sysroot, exactly like the player build does, so the
result keeps GLIBC_2.17 symbol versions and runs on the device.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent

STUBS = [
    ('libc.so.6', 'GLIBC_2.17', [
        '__libc_start_main', 'printf', 'puts', 'fflush', 'stdout', 'fopen', 'fclose', 'fgets',
        'snprintf', 'vsnprintf', 'strtol', 'strcmp', 'strncmp', 'strchr', 'strtok_r', 'strlen',
        'memcpy', 'memset', 'malloc', 'calloc', 'free', 'setenv',
        'open', 'read', 'write', 'close', 'fcntl', 'ioctl', 'mkdir', 'unlink', 'pipe', 'dup2', 'access',
        'fork', 'execv', 'execl', 'waitpid', 'kill', 'poll', 'usleep', 'sync', 'pipe2',
        'socket', 'bind', 'listen', 'accept4', 'send', 'sendto', 'setsockopt', 'inet_pton', 'inet_ntop',
        'clock_gettime', 'sigaction', 'signal', 'opendir', 'readdir', 'closedir',
        '_exit', '__errno_location',
    ]),
    ('libdl.so.2', 'GLIBC_2.17', ['dlopen', 'dlsym', 'dlerror']),
]

CRT_START = """
extern int main(int argc, char **argv);
extern int __libc_start_main(int (*m)(int, char **), int argc, char **argv,
                             void (*init)(void), void (*fini)(void),
                             void (*rtld_fini)(void), void *stack_end);
__attribute__((naked)) void _start(void) {
    __asm__ volatile(
        "mov x29, #0\\n"
        "mov x30, #0\\n"
        "ldr x1, [sp]\\n"
        "add x2, sp, #8\\n"
        "adrp x0, main\\n"
        "add x0, x0, :lo12:main\\n"
        "mov x3, #0\\n"
        "mov x4, #0\\n"
        "mov x5, #0\\n"
        "mov x6, sp\\n"
        "b __libc_start_main\\n"
    );
}
"""

SOURCES = ['main.c', 'osd.c', 'keys.c', 'menu.c', 'stream.c']


def make_stub(clang, out_dir, soname, version, symbols):
    stem = out_dir / soname.replace('.', '_')
    lines = []
    for s in symbols:
        # data symbols need a real object, not a function body
        lines.append('void *stdout;\n' if s == 'stdout' else f'void {s}(void) {{}}\n')
    stem.with_suffix('.c').write_text(''.join(lines))
    map_file = stem.with_suffix('.map')
    map_file.write_text(f'{version} {{ global: ' + ' '.join(f'{s};' for s in symbols) + ' local: *; };\n')
    subprocess.run([
        clang, '--target=aarch64-linux-gnu', '-shared', '-nostdlib', '-fPIC',
        '-fno-builtin', '-w', '-fuse-ld=lld',
        str(stem.with_suffix('.c')),
        f'-Wl,-soname,{soname}',
        f'-Wl,--version-script,{map_file}',
        '-o', str(out_dir / soname),
    ], check=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--clang', default='clang')
    p.add_argument('--sysroot', default='/usr/aarch64-linux-gnu')
    p.add_argument('--output', type=Path)
    args = p.parse_args()
    output = args.output or ROOT / 'dist/xreal_launcher'
    output.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        stubs = td_path / 'stubs'
        stubs.mkdir()
        for soname, ver, syms in STUBS:
            make_stub(args.clang, stubs, soname, ver, syms)
        crt = td_path / 'crt_start.c'
        crt.write_text(CRT_START)
        subprocess.run([
            args.clang, '--target=aarch64-linux-gnu', '-std=gnu17', '-O2', '-nostdlib',
            '-fuse-ld=lld', '-Wall', '-Wextra', '-Werror',
            '-mcpu=cortex-a53', '-mfix-cortex-a53-835769', '-Wl,--fix-cortex-a53-843419',
            '-isystem', f'{args.sysroot}/include',
            '-Wl,--dynamic-linker,/lib/ld-linux-aarch64.so.1',
            '-Wl,--disable-new-dtags,-rpath,/usrdata/pilot/bin:/lib:/usr/lib',
            '-Wl,--no-undefined',
            str(crt), *[str(ROOT / 'src' / src) for src in SOURCES],
            '-L', str(stubs),
            *[f'-l:{soname}' for soname, _, _ in STUBS],
            '-o', str(output),
        ], check=True)
    print(f'Built {output} ({output.stat().st_size} bytes)')


if __name__ == '__main__':
    main()
