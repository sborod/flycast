"""Snapshot the Flycast working tree and exactly one dependency source on the host."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
MODULES = {
    "core/deps/asio": "d3402006e84efb6114ff93e4f2b8508412ed80d5",
    "core/deps/googletest": "e39786088138f2749d64e9e90e0f9902daa77c40",
    "core/deps/libchdr": "5f82799f2c8cad1e9cd26d39a0f8d36369a5534b",
    "core/deps/tinygettext": "41572a67f96013691685a38f0032f3c97aa34f79",
}
# SHA-256 of all 1909 sorted sha256sum lines, relative to the cache root.
# Derived from the review-src/ entries of research2/build/run.G4wxmEGF/inputs.sha256.
CACHE_SHA256 = "c1feb8d161402c253e74071c19b1ec817a5a7a90ace5e223bd6fb7c6dabb1f7a"


def git(root, *args):
    return subprocess.check_output(
        ["git", "--no-optional-locks", "-c", "core.fsmonitor=false", "-C", root, *args],
        env=dict(os.environ, GIT_NO_LAZY_FETCH="1", GIT_ALLOW_PROTOCOL=""),
        text=True,
    )


def git_files(root):
    for row in git(root, "ls-files", "-s", "-z").split("\0")[:-1]:
        info, path = row.split("\t", 1)
        mode, digest, stage = info.split()
        if stage != "0":
            raise SystemExit(f"Unmerged index entry: {path}")
        yield path, mode, digest


def dependencies(links, cache):
    for name in MODULES:
        if cache:
            if links.get(name) != MODULES[name]:
                raise SystemExit(f"Cache not approved for current gitlink: {name}")
            for path in (cache / name).rglob("*"):
                if path.is_symlink() or not (path.is_dir() or path.is_file()):
                    raise SystemExit(f"Unexpected cache entry: {path}")
                if path.is_file():
                    yield path.relative_to(cache).as_posix(), path
        else:
            module = ROOT / name
            if not (module / ".git").exists() or git(module, "rev-parse", "HEAD").strip() != links.get(name):
                raise SystemExit(f"Initialize {name} at {links.get(name)} or supply --cache CHECKOUT")
            if git(module, "status", "--porcelain", "--untracked-files=no"):
                raise SystemExit(f"Modified submodule: {name}")
            for path, mode, _ in git_files(module):
                if mode == "160000":
                    raise SystemExit(f"Unexpected nested submodule: {name}/{path}")
                yield f"{name}/{path}", module / path


def manifest(hashes):
    return "".join(f"{digest}  {name}\n" for name, digest in sorted(hashes.items())).encode()


def snapshot(out, cache):
    links = {p: sha for p, mode, sha in git_files(ROOT) if mode == "160000"}
    module_dirs = tuple(p + "/" for p in links)
    # Include new, uncommitted sources in the same roots as the libretro build.
    paths = git(ROOT, "ls-files", "-z", "--cached", "--others", "--exclude-standard",
                "--", "CMakeLists.txt", "core", "shell", "fonts", "intl", "resources", "tests")
    sources = {p: ROOT / p for p in paths.split("\0")[:-1]
               if p not in links and not p.startswith(module_dirs)
               and p != "core/version.h" and not p.endswith((".orig", ".rej"))
               and (ROOT / p).is_file()}
    deps = dict(dependencies(links, cache))
    old = out / "src"
    hashes = {}
    metadata = [f"Flycast HEAD {git(ROOT, 'rev-parse', 'HEAD').strip()} (working tree)",
                "Dependencies: " + ("verified offline cache" if cache else "git submodules")]
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        tree = Path(tmp) / "src"
        for name, source in (sources | deps).items():
            if "\n" in name or "\\" in name:
                raise SystemExit(f"Invalid manifest path: {name!r}")
            data = source.read_bytes()
            hashes[name] = hashlib.sha256(data).hexdigest()
            dest, prev = tree / name, old / name
            dest.parent.mkdir(parents=True, exist_ok=True)
            if source.is_symlink():
                target = os.readlink(source)
                if os.path.isabs(target) or not (dest.parent / target).resolve().is_relative_to(tree):
                    raise SystemExit(f"External symlink: {name}")
                dest.symlink_to(target)
                metadata.append(f"Link: {name} -> {target}")
            elif (prev.is_file() and not prev.is_symlink()
                  and (prev.stat().st_mode & 0o111) == (source.stat().st_mode & 0o111)
                  and prev.read_bytes() == data):
                # Only link within the disposable output. Keep mtimes for Ninja.
                os.link(prev, dest)
            else:
                dest.write_bytes(data)
                dest.chmod(0o755 if source.stat().st_mode & 0o111 else 0o644)
        dep_manifest = manifest({p: hashes[p] for p in deps})
        digest = hashlib.sha256(dep_manifest).hexdigest()
        if cache and digest != CACHE_SHA256:
            raise SystemExit(f"Cache manifest mismatch: {len(deps)} files, {digest}; expected {CACHE_SHA256}")
        metadata.append(f"{len(deps)} dependency files, manifest SHA-256 {digest}")
        metadata.extend(f"Gitlink {links[p]} {p}" for p in MODULES)
        metadata.append(f"{len(hashes)} input files")
        # configure_file regenerates this only when its contents need to change.
        version = old / "core/version.h"
        if version.is_file() and not version.is_symlink():
            os.link(version, tree / "core/version.h")
        if old.exists():
            old.rename(Path(tmp) / "old")
        tree.rename(old)
    (out / "dependencies.sha256").write_bytes(dep_manifest)
    (out / "inputs.sha256").write_bytes(manifest(hashes))
    (out / "sources.txt").write_text("\n".join(metadata) + "\n")


def main():
    out = Path(sys.argv[1]).resolve()
    cache = Path(sys.argv[2]) if sys.argv[2] else None
    if out.is_relative_to(ROOT) or (cache and out.is_relative_to(cache)):
        raise SystemExit("Use a separate output directory outside the source and cache")
    out.mkdir(parents=True, exist_ok=True)
    marker = out / ".coreelec-build"
    mode = "package" if sys.argv[3] == "package" else ("cache" if cache else "submodules")
    if any(out.iterdir()) and (not marker.is_file() or marker.read_text().strip() != mode):
        raise SystemExit(f"Choose a fresh --out directory for {mode}: {out}")
    if mode != "package":
        snapshot(out, cache)
    marker.write_text(mode + "\n")
    print(out)


if __name__ == "__main__":
    main()
