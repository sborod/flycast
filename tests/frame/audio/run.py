#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the libretro PCM tests offline, with and without the frame clock."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]


def main():
    with tempfile.TemporaryDirectory(dir=HERE) as tmp:
        env = dict(os.environ, TMPDIR=tmp, CLANG_MODULE_CACHE_PATH=str(Path(tmp) / "modules"))
        for mode in ([], ["-DLIBRETRO_FRAME_CLOCK"]):
            exe = Path(tmp) / "pcm"
            command = [
                *shlex.split(os.environ.get("CXX", "c++")),
                *shlex.split(os.environ.get("CXXFLAGS", "")),
                "-std=c++17", "-pthread", "-DLIBRETRO", *mode, "-UNDEBUG",
                "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                "-Icore", "-Icore/deps/nowide/include", "-Icore/deps/libretro-common/include",
                "-Ishell/libretro", "shell/libretro/audiostream.cpp", HERE / "pcm.cpp",
                "-o", exe,
            ]
            subprocess.run(command, cwd=ROOT, env=env, check=True)
            subprocess.run([exe], cwd=tmp, env=env, check=True, timeout=15)


if __name__ == "__main__":
    main()
