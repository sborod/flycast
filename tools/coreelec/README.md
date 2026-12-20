# CoreELEC arm64 release candidate

Run `build.sh` from any directory with Bash, Python 3.9+, Git and a local
Docker daemon. The driver checks the image ID of `robot13-flycast:bookworm`
and runs that ID with `--pull=never --network none`. It never installs an
addon. Example from a Flycast checkout:

```sh
tools/coreelec/build.sh --prepare-only
tools/coreelec/build.sh --piers ../game.libretro.flycast-0.1.0.71-Piers
```

By default the checkout must have clean, initialized `core/deps/{asio,googletest,libchdr,tinygettext}`
submodules at the gitlinks recorded in the index. To use the historical
offline snapshot, select it explicitly for **every** invocation:

```sh
tools/coreelec/build.sh --cache ../review-src --prepare-only
tools/coreelec/build.sh --cache ../review-src --piers ../game.libretro.flycast-0.1.0.71-Piers
```

`--out` defaults to the checkout path with `-build` appended. Use separate
empty directories when changing dependency sources or testing an existing
ELF. Run one command at a time per output directory. `--prepare-only` runs
CMake and `ninja -n`; the compiler checks performed by CMake are expected.
Omit `--piers` to build only `flycast_libretro.so`. For a packaging test:

```sh
tools/coreelec/build.sh --out ../production-build/check-package \
    --piers ../game.libretro.flycast-0.1.0.71-Piers \
    --package-only ../research2/build/run.G4wxmEGF/flycast_libretro.so \
    --sha256 ce2aa8a562edcf7fa8d3e5b7f0b56498ca674ac08e41ecff580f06ca824754f9
```

## Reproducibility

* `src/` is a fresh snapshot of `CMakeLists.txt`, `core`, `shell`, `fonts`,
  `intl`, `resources` and `tests`, including changes and new non-ignored files.
  The driver skips gitlinks, `.orig`, `.rej` and the checkout's generated
  `core/version.h`. It reuses unchanged files from the previous output to
  preserve their mtimes. CMake runs in `/out/build`; Ninja reuses its graph,
  dependency database and objects. The checkout and cache stay on the host.
* The cache lock in `prepare.py` is the SHA-256 of all 1,909 `sha256sum`
  lines, sorted by relative path. The source is the `F review-src/` subset
  of `research2/build/run.G4wxmEGF/inputs.sha256`, with that prefix stripped.
  This pins the exact cache bytes, including zlib's `zconf.h.included`.
  Full equivalence to the gitlink trees has not been established. In
  submodule mode zlib may rename `zconf.h` inside the snapshot during CMake.
* `package.py` pins all 81 add-on files from the same run's
  `piers-inputs.sha256`, relative to the Piers checkout. It checks the ELF
  digest, architecture and libretro exports. The payload is built directly
  from those inputs. The build timestamp and ZIP timestamps use
  `SOURCE_DATE_EPOCH=1797724800` (2026-12-20 UTC). The RC version is
  `0.1.0.72.0`. Six scheduler options and the two OpenMP options are hidden.
* No Kodi patches or external headers are applied. The frame clock variant
  reports `0.1.0` as its core version (`0001`); `0002` and `0003` concern
  Android. The branch already defines `dump_unique_textures` (`0004`).
  Piers contains that setting twice; only one copy goes into `settings.xml`.

The output contains `build.log`, `ninja-dry-run.log` (prepare only),
`package.log` (if requested), the flags and image ID, and per-file
SHA-256 manifests. Example checks from the output directory using GNU
`sha256sum` (use `shasum -a 256` on macOS):

```sh
sha256sum -c build-manifest.sha256
(cd src && sha256sum -c ../prepared.sha256)
sha256sum -c flycast_libretro.so.sha256       # after building the core
sha256sum -c package-manifest.sha256         # after packaging
```

`inputs.sha256` and `dependencies.sha256` describe the source files before
CMake. Check `tools.sha256` and `package-tools.sha256` in this script
directory, `piers-inputs.sha256` in the Piers checkout and `members.sha256`
in an extracted package. The actual checkout HEAD is in `sources.txt`;
the input manifest also covers local changes.
