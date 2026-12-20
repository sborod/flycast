#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
exec docker run --rm --pull=never --network none --read-only --tmpfs /tmp:exec \
	-v "$root:/work:ro" -w /work -e EGL_PLATFORM=surfaceless \
	-e LIBGL_ALWAYS_SOFTWARE=1 -e MESA_SHADER_CACHE_DISABLE=true \
	robot13-flycast:bookworm sh -ec '
	dir=shell/libretro/video
	g++ -std=c++17 -O2 -Wall -Wextra -Werror -pedantic -pthread \
		-Icore/deps/libretro-common/include "$dir/egl_backend.cpp" "$dir/egl_tests/test.cpp" \
		-rdynamic -Wl,--wrap=glob,--wrap=open,--wrap=ioctl,--wrap=eglGetPlatformDisplay \
		-Wl,--wrap=eglGetProcAddress,--wrap=eglQueryString,--wrap=eglCreateImage,--wrap=eglDestroyImage \
		-o /tmp/test -lEGL -lGLESv2 -ldl
	exec /tmp/test'
