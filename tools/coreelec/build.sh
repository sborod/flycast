#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail

here=$(cd -- "$(dirname -- "$0")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)
out=${root}-build
cache= piers= elf= expected=
action=build
usage() {
    cat <<EOF
Usage: build.sh [--out DIR] [--cache CHECKOUT] [--prepare-only | --piers PIERS]
       build.sh [--out DIR] --package-only ELF --sha256 HASH --piers PIERS
Default: git submodules, build in ${root}-build. CHECKOUT contains core/deps/.
--prepare-only configures CMake and runs Ninja in dry-run mode only.
PIERS contains game.libretro.flycast/addon.xml.in and resources/.
EOF
}
die() { echo "$*" >&2; exit 1; }
directory() { (cd -- "${1:?missing directory}" && pwd -P); }
while (($#)); do
    case "$1" in
        --out) out=${2:?missing output directory}; shift ;;
        --cache) cache=$(directory "$2"); shift ;;
        --piers) piers=$(directory "$2"); shift ;;
        --prepare-only) action=prepare ;;
        --package-only) elf=${2:?missing ELF}; shift ;;
        --sha256) expected=${2:?missing SHA-256}; shift ;;
        --help|-h) usage; exit 0 ;;
        *) usage >&2; exit 2 ;;
    esac
    shift
done
if [[ -n $piers && ! -f $piers/game.libretro.flycast/addon.xml.in ]]; then
    die "Missing game.libretro.flycast/addon.xml.in in $piers"
fi
if [[ -n $elf ]]; then
    [[ -z $cache && $action == build && -n $piers && $expected =~ ^[0-9a-f]{64}$ ]] ||
        die "--package-only requires --piers and --sha256, without --cache or --prepare-only"
    [[ -f $elf ]] || die "Missing ELF: $elf"
    elf=$(directory "$(dirname -- "$elf")")/$(basename -- "$elf")
    action=package
elif [[ -n $expected || ( $action == prepare && -n $piers ) ]]; then
    usage >&2
    exit 2
fi

image=robot13-flycast:bookworm
id=sha256:6a17951fd8746b148e4a56c4d7d8783370c1cdde5b551699f3edde21d2e7ccd6
[[ $(docker image inspect "$image" --format '{{.Id}}') == "$id" ]] ||
    die "Expected local $image $id"
out=$(python3 -B "$here/prepare.py" "$out" "$cache" "$action")
echo "Output: $out"
echo "$image $id" >"$out/image.txt"
run=(docker run --rm --pull=never --network none --read-only --cpus=4
     --user "$(id -u):$(id -g)" --tmpfs /tmp:rw,exec,nosuid,nodev,size=1g
     -e HOME=/tmp -e SOURCE_DATE_EPOCH=1797724800 -e TZ=UTC -e LC_ALL=C.UTF-8
     --mount "type=bind,src=$here,dst=/tools,readonly"
     --mount "type=bind,src=$out,dst=/out" -w /out)
if [[ $action != package ]]; then
    "${run[@]}" --entrypoint /bin/bash "$id" /tools/compile.sh "$action" \
        2>&1 | tee "$out/build.log"
    elf=$out/flycast_libretro.so
fi
if [[ -n $piers ]]; then
    if [[ $action == build ]]; then
        read -r expected _ <"$out/flycast_libretro.so.sha256"
    fi
    "${run[@]}" --mount "type=bind,src=$piers/game.libretro.flycast,dst=/piers/game.libretro.flycast,readonly" \
        --mount "type=bind,src=$elf,dst=/core.so,readonly" \
        --entrypoint python3 "$id" -Bu /tools/package.py "$expected" \
        2>&1 | tee "$out/package.log"
fi
