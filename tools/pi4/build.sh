#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds for a Raspberry Pi 4 on an x86 PC: under a minute where the Pi takes ten.
#   PI_SYSROOT=/path/to/a/copy/of/the/pi tools/pi4/build.sh [BUILD_DIR [JOBS]]
# Needs g++-aarch64-linux-gnu of the Pi's own GCC version (14.2 on Debian 13), and in
# PI_SYSROOT the Pi's /usr/include and /usr/lib/aarch64-linux-gnu with libsdl2-dev in.
# CHEEVOS_VERSION is what RetroAchievements is told: a DSperate release, not the tag of a build of one's own.
# The program is BUILD_DIR/src/frontend/sdl/dsperate.
set -eu
: "${PI_SYSROOT:?set it to a copy of the Pi: the folder that holds its usr}"
src=$(cd "$(dirname "$0")/../.." && pwd)
out=${1:-$src/build/pi4}; jobs=${2:-$(nproc)}
lib=$PI_SYSROOT/usr/lib/aarch64-linux-gnu
mkdir -p "$out/sdl2"; out=$(cd "$out" && pwd)
# SDL2 alone: with all of the sysroot's libraries in the path the linker would take its libc.so script too.
ln -sf "$(readlink -f "$lib/libSDL2.so")" "$out/sdl2/libSDL2.so"
export PKG_CONFIG_LIBDIR="$lib/pkgconfig:$PI_SYSROOT/usr/share/pkgconfig" PKG_CONFIG_SYSROOT_DIR="$PI_SYSROOT"
cmake -S "$src" -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DDSPERATE_PI4=ON -DDSPERATE_CHEEVOS_VERSION="${CHEEVOS_VERSION:-4.6.0}" \
  -DCMAKE_TOOLCHAIN_FILE="$src/cmake/aarch64-linux-gnu.cmake" -DDSPERATE_VULKAN_INCLUDE="$PI_SYSROOT/usr/include" \
  -DCMAKE_C_FLAGS="-ffile-prefix-map=$src/=" -DCMAKE_CXX_FLAGS="-ffile-prefix-map=$src/=" \
  -DCMAKE_EXE_LINKER_FLAGS="-L$out/sdl2 -Wl,-rpath-link,$lib:$lib/pulseaudio"
ninja -C "$out" -j "$jobs" dsperate dsperate-headless
