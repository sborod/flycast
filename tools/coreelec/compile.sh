#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run by build.sh in the pinned, offline arm64 container.
set -euo pipefail
[[ $PWD == /out && $(uname -m) == aarch64 ]]
cat image.txt sources.txt
echo "SOURCE_DATE_EPOCH=$SOURCE_DATE_EPOCH" >toolchain.txt
dpkg-query -W gcc g++ binutils cmake ninja-build python3 libc6 zlib1g libgles-dev \
    libegl-dev libpng-dev >>toolchain.txt
(cd /tools && sha256sum build.sh prepare.py compile.sh) >tools.sha256
(cd src && sha256sum --quiet -c ../inputs.sha256)

flags=(-G Ninja -DCMAKE_BUILD_TYPE=Release
       "-DCMAKE_C_FLAGS_RELEASE=-O3 -DNDEBUG -mcpu=cortex-a55"
       "-DCMAKE_CXX_FLAGS_RELEASE=-O3 -DNDEBUG -mcpu=cortex-a55"
       -DLIBRETRO=ON -DLIBRETRO_FRAME_CLOCK=ON -DUSE_GLES=ON
       -DUSE_VULKAN=OFF -DUSE_OPENMP=OFF -DUSE_HOST_LIBZIP=OFF
       -DUSE_ALSA=OFF -DUSE_LIBAO=OFF -DUSE_PULSEAUDIO=OFF
       -DUSE_BREAKPAD=OFF -DUSE_LUA=OFF -DUSE_DX9=OFF -DUSE_DX11=OFF
       -DENABLE_ZSTD=OFF)
printf '%s\n' "${flags[@]}" >flags.txt
cmake -S src -B build "${flags[@]}"
grep -qx 'LIBRETRO_FRAME_CLOCK:BOOL=ON' build/CMakeCache.txt
grep -q -- '-DLIBRETRO_FRAME_CLOCK' build/build.ninja
(cd src && find . \( -type f -o -type l \) -print0 | sort -z | xargs -0 sha256sum) >prepared.sha256
sha256sum image.txt sources.txt toolchain.txt tools.sha256 flags.txt \
    inputs.sha256 dependencies.sha256 prepared.sha256 >build-manifest.sha256

if [[ $1 == prepare ]]; then
    ninja -C build -n flycast_libretro >ninja-dry-run.log
    tail -1 ninja-dry-run.log
    echo "Dry run only; no core built."
    exit 0
fi
[[ $1 == build ]]
ninja -C build -j4 flycast_libretro frame_clock_test frame_frontend
build/frame_clock_test
strip --strip-unneeded -o flycast_libretro.so.tmp build/flycast_libretro.so
mv flycast_libretro.so.tmp flycast_libretro.so
readelf -hnd flycast_libretro.so >elf.txt
nm -D --defined-only flycast_libretro.so >>elf.txt
grep NEEDED elf.txt
sha256sum flycast_libretro.so | tee flycast_libretro.so.sha256
