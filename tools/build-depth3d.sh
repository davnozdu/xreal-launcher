#!/bin/sh
# Local ARM64 update for an existing launcher install. Models stay in local dist.
set -eu
cd "$(dirname "$0")/.."
assets=${1:-../xreal-one-pro-player/3d-assets}
out=dist/depth3d
mkdir -p "$out/opt/bin" "$out/opt/var" "$out/opt/3d/new" "$out/opt/3d/old"
if [ "$(uname)" = Darwin ]; then
    h=$(brew --prefix zig)/lib/zig/libc/include
    export C_INCLUDE_PATH="$h/aarch64-linux-gnu:$h/generic-glibc:$h/aarch64-linux-any:$h/any-linux-any"
fi
python3 build.py --target launcher --output "$out/opt/bin/xreal_launcher"
zig cc -target aarch64-linux-gnu.2.17 -mcpu=cortex_a53 -O2 -s -o "$out/opt/var/dpgdc" dp/dpgdc.c dp/depth3d.c -ldl -lpthread -lm
install -m 644 "$assets/models/mono_depth_heavy.npubin" "$out/opt/3d/new/"
install -m 644 "$assets/old/models/mono_depth_heavy.npubin" "$out/opt/3d/old/"
install -m 755 device/opt/cpufreqd.sh "$out/opt/"
install -m 755 device/opt/bin/dp-fps.sh "$out/opt/bin/"
cd "$out"
shasum -a 256 opt/bin/xreal_launcher opt/var/dpgdc opt/cpufreqd.sh opt/bin/dp-fps.sh opt/3d/*/*.npubin > SHA256SUMS
COPYFILE_DISABLE=1 tar czf ../xreal-depth3d-arm64.tar.gz SHA256SUMS opt/bin/xreal_launcher opt/var/dpgdc opt/cpufreqd.sh opt/bin/dp-fps.sh opt/3d/*/*.npubin
