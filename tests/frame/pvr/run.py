#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline C++17 PVR test. No GL context, CMake build or game data needed."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]


def main():
    with tempfile.TemporaryDirectory(dir=HERE) as tmp:
        env = dict(os.environ, TMPDIR=tmp, CLANG_MODULE_CACHE_PATH=str(Path(tmp) / "modules"))
        exe = Path(tmp) / "pvr"
        flags = [
            *shlex.split(os.environ.get("CXX", "c++")),
            *shlex.split(os.environ.get("CXXFLAGS", "")),
            "-std=c++17", "-pthread", "-UNDEBUG", "-DTARGET_NO_REC", "-DLIBRETRO",
            "-DUSE_OPENGL", "-DGLM_ENABLE_EXPERIMENTAL", "-Icore", "-Icore/deps",
            "-Icore/deps/glm", "-Icore/deps/nowide/include", "-Ishell/libretro",
            "-Icore/deps/libretro-common/include",
        ]
        pvr = ["core/hw/pvr/Renderer_if.cpp", "core/hw/pvr/ta_ctx.cpp", "core/rend/transform_matrix.cpp"]
        gles = ["core/rend/gles/" + f + ".cpp" for f in ("gles", "gldraw", "gltex")]
        for mode in ([], ["-DLIBRETRO_FRAME_CLOCK"]):
            subprocess.run([*flags, *mode, "-fsyntax-only", *pvr, *gles], cwd=ROOT, env=env, check=True)
        common = [
            *flags, "-DLIBRETRO_FRAME_CLOCK", "-DFLYCAST_TEST_FILES",
            "-ffunction-sections", "-fdata-sections", "-fvisibility=hidden",
            "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections",
        ]
        for sources in (
            [HERE / "ingress.cpp"],
            [*pvr, "core/hw/pvr/ta.cpp", "core/hw/pvr/ta_vtx.cpp", "core/hw/pvr/ta_util.cpp", HERE / "worker.cpp"],
            ["core/rend/transform_matrix.cpp", HERE.parent / "geometry.cpp"],
        ):
            subprocess.run([*common, *sources, "-o", exe], cwd=ROOT, env=env, check=True)
            subprocess.run([exe], cwd=tmp, env=env, check=True, timeout=30)


if __name__ == "__main__":
    main()
