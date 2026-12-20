#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Test the AICA mixer offline. Use --compare REV to replay against a Git revision."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
SOURCE = Path("core/hw/aica/sgc_if.cpp")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compare", metavar="REV")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=HERE) as tmp:
        work = Path(tmp)
        env = dict(os.environ, TMPDIR=tmp, CLANG_MODULE_CACHE_PATH=str(work / "modules"))

        def replay(name, include):
            exe = work / name
            command = [
                *shlex.split(os.environ.get("CXX", "c++")), "-std=c++17",
                *shlex.split(os.environ.get("CXXFLAGS", "-O3")),
                "-UNDEBUG", "-DLIBRETRO", "-DLIBRETRO_FRAME_CLOCK",
                "-I", include, "-Icore/hw/aica", "-Icore", "-Icore/deps",
                "-Icore/deps/nowide/include", "-Icore/deps/libretro-common/include",
                "-Ishell/libretro", HERE / "mixer.cpp", "core/hw/aica/aica_mem.cpp", "-o", exe,
            ]
            subprocess.run(command, cwd=ROOT, env=env, check=True)
            return subprocess.check_output([exe], cwd=work, env=env, timeout=15)

        result = replay("current", SOURCE.parent)
        if args.compare:
            original = subprocess.check_output(
                ["git", "show", f"{args.compare}:{SOURCE.as_posix()}"], cwd=ROOT)
            (work / SOURCE.name).write_bytes(original)
            reference = replay("reference", work)
            if reference != result:
                pos = next((i for i, (a, b) in enumerate(zip(reference, result)) if a != b),
                           min(len(reference), len(result)))
                raise SystemExit(f"AICA mismatch at byte {pos}: {len(reference)} vs {len(result)} bytes")
            print(f"PASS: {len(result)} identical bytes of PCM, MIXS and state vs {args.compare}")


if __name__ == "__main__":
    main()
