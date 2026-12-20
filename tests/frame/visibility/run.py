#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the actual TA index builder and screen transform without GL."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]


def main():
    with tempfile.TemporaryDirectory(prefix="flycast-visibility-") as tmp:
        env = dict(os.environ, TMPDIR=tmp, CLANG_MODULE_CACHE_PATH=str(Path(tmp) / "modules"))
        exe = Path(tmp) / "visibility"
        command = [
            *shlex.split(os.environ.get("CXX", "c++")),
            *shlex.split(os.environ.get("CXXFLAGS", "-O2")),
            "-std=c++17", "-UNDEBUG", "-DTARGET_NO_REC", "-DLIBRETRO",
            "-DLIBRETRO_FRAME_CLOCK", "-DUSE_OPENGL", "-DGLM_ENABLE_EXPERIMENTAL",
            "-Icore", "-Icore/deps", "-Icore/deps/glm", "-Icore/deps/nowide/include",
            "-Ishell/libretro", "-Icore/deps/libretro-common/include",
            "-ffunction-sections", "-fdata-sections", "-fvisibility=hidden",
            "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections",
            "core/hw/pvr/ta_util.cpp", "core/rend/transform_matrix.cpp",
            HERE / "visibility.cpp", "-o", exe,
        ]
        subprocess.run(command, cwd=ROOT, env=env, check=True)
        subprocess.run([exe], cwd=tmp, env=env, check=True, timeout=30)


if __name__ == "__main__":
    main()
