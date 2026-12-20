"""Build a deterministic CoreELEC RC from the mounted Piers sources and ELF."""
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import sys
import time
import xml.etree.ElementTree as ET
import zipfile

ADDON = "game.libretro.flycast"
VERSION = "0.1.0.72.0"
PIERS = Path("/piers")
ELF = Path("/core.so")
# All 81 SHA-256 lines from the Piers addon directory, including its name.
PIERS_SHA256 = "f0f8d0ffaf14a9a3388e453853d43fb2031f710c9139f0f6a41a259ba2803e7e"
HIDDEN = {
    "threaded_rendering", "vblank_pacing", "auto_skip_frame", "frame_skipping",
    "detect_vsync_swap_interval", "delay_frame_swapping",
    "texupscale", "texupscale_max_filtered_texture_size",
}
DEFAULTS = dict(region="Europe", broadcast="PAL", cable_type="VGA", hle_bios="enabled",
                enable_dsp="disabled", upnp="disabled", dcnet="disabled",
                anisotropic_filtering="off", alpha_sorting="per-strip (fast, least accurate)")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def manifest(files):
    return "".join(f"{sha(data)}  {name}\n" for name, data in sorted(files.items())).encode()


def inputs(expected):
    files = {}
    for path in (PIERS / ADDON).rglob("*"):
        if path.is_symlink() or not (path.is_dir() or path.is_file()):
            raise SystemExit(f"Unexpected Piers entry: {path}")
        if path.is_file():
            files[str(path.relative_to(PIERS))] = path.read_bytes()
    listing = manifest(files)
    if sha(listing) != PIERS_SHA256:
        raise SystemExit(f"Piers input mismatch: {len(files)} files, {sha(listing)}; expected {PIERS_SHA256}")
    core = ELF.read_bytes()
    if sha(core) != expected:
        raise SystemExit(f"ELF SHA-256 mismatch: got {sha(core)}, expected {expected}")
    if len(core) < 64 or core[:6] != b"\x7fELF\x02\x01" or struct.unpack_from("<HH", core, 16) != (3, 183):
        raise SystemExit("Expected an AArch64 little-endian ELF shared object")
    symbols = subprocess.check_output(["nm", "-D", "--defined-only", ELF], text=True)
    exports = {line.split()[-1] for line in symbols.splitlines()}
    required = {"retro_" + s for s in (
        "api_version init deinit get_system_info get_system_av_info set_environment "
        "set_video_refresh set_input_poll set_input_state set_audio_sample set_audio_sample_batch "
        "set_controller_port_device load_game load_game_special unload_game run reset "
        "serialize serialize_size unserialize get_region get_memory_data get_memory_size "
        "cheat_reset cheat_set").split()}
    if required - exports:
        raise SystemExit(f"Missing libretro exports: {sorted(required - exports)}")
    print(f"Piers: {len(files)} files, manifest SHA-256 {PIERS_SHA256}")
    print(f"ELF: AArch64, {len(exports)} exports, SHA-256 {expected}")
    Path("piers-inputs.sha256").write_bytes(listing)
    files[f"{ADDON}/{ADDON}.so"] = core
    return files


def xml(node):
    return ET.tostring(node, encoding="utf-8", xml_declaration=True)


def settings(data):
    root = ET.fromstring(data)
    seen = set()
    for category in root.findall("section/category"):
        for group in category.findall("group"):
            for setting in group.findall("setting"):
                name = setting.attrib["id"].removeprefix("reicast_")
                if name in HIDDEN or (name == "dump_unique_textures" and name in seen):
                    group.remove(setting)
                    continue
                if name in seen:
                    raise SystemExit(f"Duplicate setting: {name}")
                seen.add(name)
                options = setting.find("constraints/options")
                if name == "internal_resolution":
                    for option in list(options):
                        if option.text not in {"320x240", "640x480"}:
                            options.remove(option)
                if name in DEFAULTS:
                    setting.find("default").text = DEFAULTS[name]
                if setting.findtext("default") not in {o.text for o in options}:
                    raise SystemExit(f"Invalid default: {name}")
            if not group.findall("setting"):
                category.remove(group)
        if not category.findall("group"):
            root.find("section").remove(category)
    if not seen.issuperset(DEFAULTS.keys() | {"internal_resolution", "dump_unique_textures"}):
        raise SystemExit("Incomplete Piers setting set")
    print(f"Settings: {len(seen)} unique IDs")
    return xml(root)


def package(expected):
    files = inputs(expected)
    template = files.pop(f"{ADDON}/addon.xml.in")
    meta = ET.fromstring(template.replace(b"@PLATFORM@", b"linux")
                         .replace(b"@LIBRARY_FILENAME@", (ADDON + ".so").encode()))
    meta.set("version", VERSION)
    client = meta.find("extension[@point='kodi.gameclient']")
    client.find("extensions").text = "gdi|chd|cdi"
    client.find("supports_standalone").text = "false"
    files[f"{ADDON}/addon.xml"] = xml(meta)
    path = f"{ADDON}/resources/settings.xml"
    files[path] = settings(files[path])

    date = time.gmtime(int(os.environ["SOURCE_DATE_EPOCH"]))[:6]
    target = Path(f"{ADDON}-{VERSION}-aml-aarch64.zip")
    tmp = target.with_suffix(".zip.tmp")
    with zipfile.ZipFile(tmp, "w") as archive:
        for name, data in sorted(files.items()):
            info = zipfile.ZipInfo(name, date)
            info.external_attr = (0o100755 if name.endswith(".so") else 0o100644) << 16
            archive.writestr(info, data, compress_type=zipfile.ZIP_DEFLATED)
    with zipfile.ZipFile(tmp) as archive:
        if archive.namelist() != sorted(files) or any(archive.read(k) != v for k, v in files.items()):
            raise SystemExit("ZIP member verification failed")
    tmp.replace(target)
    Path("members.sha256").write_bytes(manifest(files))
    digest = sha(target.read_bytes())
    Path(target.name + ".sha256").write_text(f"{digest}  {target.name}\n")
    scripts = {name: (Path("/tools") / name).read_bytes() for name in ("build.sh", "package.py")}
    Path("package-tools.sha256").write_bytes(manifest(scripts))
    records = ["image.txt", "package-tools.sha256", "piers-inputs.sha256", "members.sha256", target.name]
    Path("package-manifest.sha256").write_bytes(manifest({p: Path(p).read_bytes() for p in records}))
    print(f"{target}: {len(files)} entries, SHA-256 {digest}")


if __name__ == "__main__":
    package(sys.argv[1])
