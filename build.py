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
        'syscall', '__libc_start_main', 'printf', 'puts', 'fflush', 'stdout', 'fopen', 'fclose', 'fgets',
        'snprintf', 'vsnprintf', 'strtol', 'strtod', 'strcmp', 'strncmp', 'strncpy', 'strchr', 'strrchr', 'strtok_r', 'strlen',
        'memcpy', 'memset', 'malloc', 'calloc', 'realloc', 'free', 'setenv', 'getenv', 'ftruncate', '__isoc99_fscanf',
        'open', 'read', 'write', 'close', 'fcntl', 'pread', 'lseek', 'ioctl', 'mkdir', 'unlink', 'pipe', 'dup', 'dup2', 'access', 'mmap', 'munmap',
        'fork', 'execv', 'execl', 'setsid', 'waitpid', 'kill', 'poll', 'usleep', 'sync', 'pipe2', 'setpgid',
        'readlink', 'strtoll', 'rename', 'socket', 'recv', 'getaddrinfo', 'freeaddrinfo', 'settimeofday', 'alarm', 'strpbrk', 'strstr', 'connect', 'bind', 'listen', 'accept', 'accept4', 'send', 'sendto', 'setsockopt', 'inet_pton', 'inet_ntop',
        'mount', 'umount', 'strerror', 'clock_gettime', 'sigaction', 'signal', 'opendir', 'readdir', 'closedir',
        '_exit', '__errno_location', '__assert_fail', 'abort', 'getpid', 'fwrite', 'vfprintf', 'fputc', 'ferror', 'fputs', 'fprintf',
    ]),
    ('libdl.so.2', 'GLIBC_2.17', ['dlopen', 'dlsym', 'dlerror']),
    ('libm.so.6', 'GLIBC_2.17', ['pow', 'powf', 'ldexp', 'floor', 'floorf', 'sqrt', 'sqrtf', 'remainder', 'log2',
                                 'exp', 'expf', 'log', 'logf', 'fmod', 'fmodf',
                                 'cos', 'cosf', 'sin', 'sinf', 'asin', 'atan2', 'atan2f']),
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

SOURCES = ['main.c', 'osd.c', 'keys.c', 'menu.c', 'stream.c', 'portal.c', 'keyboard.c', 'hw.c']
MOUSE_SOURCES = ['xrealmouse.c']
VBTOOL_SOURCES = ['vbtool.c']
AUDIOD_SOURCES = ['audio/audiod_pull.c']
TIMESYNC_SOURCES = ['timesync.c']
ALS_SOURCES = ['xreal_als.c']
FPSGUARD_SOURCES = ['fpsguard.c']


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


def build_binary(clang, sysroot, stubs, crt, sources, output):
    output.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run([
        clang, '--target=aarch64-linux-gnu', '-std=gnu17', '-O2', '-nostdlib',
        '-fuse-ld=lld', '-Wall', '-Wextra', '-Werror',
        '-mcpu=cortex-a53', '-mfix-cortex-a53-835769', '-Wl,--fix-cortex-a53-843419',
        '-isystem', f'{sysroot}/include',
        '-Wl,--dynamic-linker,/lib/ld-linux-aarch64.so.1',
        '-Wl,--disable-new-dtags,-rpath,/usrdata/pilot/bin:/lib:/usr/lib',
        '-Wl,--no-undefined',
        str(crt), *[str(ROOT / 'src' / src) for src in sources],
        '-L', str(stubs),
        *[f'-l:{soname}' for soname, _, _ in STUBS],
        '-o', str(output),
    ], check=True)
    print(f'Built {output} ({output.stat().st_size} bytes)')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--clang', default='clang')
    p.add_argument('--sysroot', default='/usr/aarch64-linux-gnu')
    p.add_argument('--output', type=Path)
    p.add_argument('--target', choices=['launcher', 'mouse', 'vbtool', 'audiod', 'timesync', 'als', 'fpsguard', 'all'], default='all')
    args = p.parse_args()

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        stubs = td_path / 'stubs'
        stubs.mkdir()
        for soname, ver, syms in STUBS:
            make_stub(args.clang, stubs, soname, ver, syms)
        crt = td_path / 'crt_start.c'
        crt.write_text(CRT_START)

        if args.target in ('launcher', 'all'):
            build_binary(args.clang, args.sysroot, stubs, crt, SOURCES,
                         args.output or ROOT / 'dist/xreal_launcher')
        if args.target in ('mouse', 'all'):
            out = args.output if (args.output and args.target == 'mouse') else ROOT / 'dist/xrealmouse'
            build_binary(args.clang, args.sysroot, stubs, crt, MOUSE_SOURCES, out)
        if args.target in ('audiod', 'all'):
            out = args.output if (args.output and args.target == 'audiod') else ROOT / 'dist/xreal_audiod'
            build_binary(args.clang, args.sysroot, stubs, crt, AUDIOD_SOURCES, out)
            subprocess.run([args.clang, '--target=aarch64-linux-gnu', '-shared', '-nostdlib',
                            '-O2', '-fPIC', '-fno-omit-frame-pointer', '-fuse-ld=lld', '-Wall', '-Wextra', '-Werror',
                            '-isystem', f'{args.sysroot}/include', '-Wl,-soname,xreal_audio_shim.so',
                            str(ROOT / 'src/audio/shim.c'), '-o', str(out.with_name('xreal_audio_shim.so'))],
                           check=True)
        if args.target in ('timesync', 'all'):
            out = args.output if (args.output and args.target == 'timesync') else ROOT / 'dist/xreal_timesync'
            build_binary(args.clang, args.sysroot, stubs, crt, TIMESYNC_SOURCES, out)
        if args.target in ('vbtool', 'all'):
            out = args.output if (args.output and args.target == 'vbtool') else ROOT / 'dist/vbtool'
            build_binary(args.clang, args.sysroot, stubs, crt, VBTOOL_SOURCES, out)
        if args.target in ('fpsguard', 'all'):
            out = args.output if (args.output and args.target == 'fpsguard') else ROOT / 'dist/xreal_fpsguard'
            build_binary(args.clang, args.sysroot, stubs, crt, FPSGUARD_SOURCES, out)
        if args.target in ('als', 'all'):
            out = args.output if (args.output and args.target == 'als') else ROOT / 'dist/xreal_als'
            build_binary(args.clang, args.sysroot, stubs, crt, ALS_SOURCES, out)


if __name__ == '__main__':
    main()
