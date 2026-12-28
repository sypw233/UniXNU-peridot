#!/usr/bin/env python3
"""Append the iPhone wallpaper PNG overlay to an existing NGPUADD2 GPU addon.

Usage: pack-wallpaper-addon.py --addon BASE/gpuaddon.bin --wallpaper-dir out/wallpaper-overlay --output-dir OUT

Keeps every existing addon entry (plugin, xpc launchd cache) and owner trust
unchanged; replaces any previous ``wallpaper/`` entries with the overlay tree
built by ``scripts/make-iphone-wallpaper-overlay.py``.  The files are installed
to ``/private/var/ngpu/wallpaper`` and bindfs-unioned over the collection
directory by the kernel's ``native_gpu_addon_mount`` stage 3.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--addon', type=Path, required=True)
    parser.add_argument('--wallpaper-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()

    pack = load_module('pack_native_metal_addon', HERE / 'pack-native-metal-addon.py')
    base = args.addon.read_bytes()
    files = [entry for entry in pack.read_addon(base) if not entry[0].startswith('wallpaper/')]
    names = {entry[0] for entry in files}
    root = args.wallpaper_dir.resolve()
    wallpaper = []
    for path in sorted(root.rglob('*')):
        if not path.is_file():
            continue
        # The overlay is bind-mounted at the collection root
        # (.../iOS_17~iphone.wallpaperCollection), so its entries need the
        # Wallpapers/ directory level that lives between the root and the
        # 7565 bundle directories.
        name = 'wallpaper/Wallpapers/' + path.relative_to(root).as_posix()
        if len(name.encode()) + 1 > 160:
            raise SystemExit('wallpaper addon path too long: ' + name)
        if name in names:
            raise SystemExit('duplicate addon entry: ' + name)
        names.add(name)
        wallpaper.append((name, 0o644, path.read_bytes()))
    if not wallpaper:
        raise SystemExit('empty wallpaper overlay: ' + str(root))
    files.extend(wallpaper)
    addon = pack.pack_addon(files)
    if pack.read_addon(addon) != files:
        raise SystemExit('GPU addon readback mismatch')

    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    (output / 'gpuaddon.bin').write_bytes(addon)
    report = {
        'base_addon_sha256': sha256(base),
        'addon_sha256': sha256(addon),
        'addon_bytes': len(addon),
        'addon_entries': len(files),
        'wallpaper_entries': len(wallpaper),
        'wallpaper_bytes': sum(len(data) for _, _, data in wallpaper),
        'files': [{'name': name, 'mode': oct(mode), 'bytes': len(data)} for name, mode, data in files],
    }
    (output / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps({key: value for key, value in report.items() if key != 'files'}, indent=2))


if __name__ == '__main__':
    main()