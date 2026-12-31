#!/usr/bin/env python3
"""Append the Qualcomm Iris VPU30 firmware to an existing NGPUADD2 GPU addon.

Usage: pack-iris-firmware-addon.py --addon BASE/gpuaddon.bin --firmware vpu30_2v.mbn --output-dir OUT

Keeps every existing addon entry (the AdrenoMetal plugin, the shader-cache
worker, the AdrenoMetal bundle metadata and code-signature resources, and the
launchd xpc plist with its signature) and the owner trust bundle unchanged;
replaces any previous ``firmware/`` copy of vpu30_2v.mbn with the pinned
firmware.  The kernel's ``native_gpu_addon_install`` stage writes the entry to
``/private/var/ngpu/firmware/vpu30_2v.mbn``, the path read by
``package/PeridotIris.cpp`` stage 1 (``loadFirmwareFile``).

The pinned file is the signed 2,331,336-byte ``vpu30_2v.mbn`` from the Xiaomi
POCO F6 / Redmi Turbo 3 (peridot) ODM partition, dumped from LineageOS 23.2
peridot nightly 20261002 and published by
``redzrush101/firmware-xiaomi-peridot`` as
``qcom/palawan/xiaomi/peridot/vpu30_2v.mbn``.  The output keeps the NGPUADD2
format consumed by ``build-peridot-entry.py --gpu-addon``; pass the base
``owner-trust.bundle`` unchanged to ``--owner-trust-cache``.
"""
import argparse
import hashlib
import importlib.util
import json
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
FIRMWARE_NAME = 'firmware/vpu30_2v.mbn'
FIRMWARE_BYTES = 2331336
FIRMWARE_SHA256 = '6eea23c7c5e93be08b5b4032c86c5893d4992aabd50143ef7d48d6a169c0ae4a'


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def validate_firmware(data, expected_bytes=None, expected_sha256=None):
    if expected_bytes is None:
        expected_bytes = FIRMWARE_BYTES
    if expected_sha256 is None:
        expected_sha256 = FIRMWARE_SHA256
    if len(data) != expected_bytes:
        raise ValueError(f'firmware size {len(data)} does not match pinned {expected_bytes} bytes')
    digest = sha256(data)
    if digest != expected_sha256:
        raise ValueError(f'firmware sha256 {digest} does not match pinned {expected_sha256}')
    if data[:4] != b'\x7fELF' or data[4:6] != b'\x01\x01':
        raise ValueError('firmware is not an ELF32 little-endian image')
    return digest


def stage_firmware(base_addon, firmware, pack, name=FIRMWARE_NAME,
                   expected_bytes=None, expected_sha256=None):
    validate_firmware(firmware, expected_bytes, expected_sha256)
    files = [entry for entry in pack.read_addon(base_addon) if entry[0] != name]
    if len(name.encode()) + 1 > 160:
        raise ValueError('firmware addon path too long: ' + name)
    files.append((name, 0o644, firmware))
    addon = pack.pack_addon(files)
    if pack.read_addon(addon) != files:
        raise ValueError('GPU addon readback mismatch')
    return files, addon


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--addon', type=Path, required=True, help='existing NGPUADD2 gpuaddon.bin')
    parser.add_argument('--firmware', type=Path, required=True,
                        help='signed vpu30_2v.mbn from the peridot ODM firmware partition')
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()

    if not args.addon.is_file():
        raise SystemExit('missing base addon: ' + str(args.addon))
    if not args.firmware.is_file():
        raise SystemExit('missing firmware: ' + str(args.firmware))

    pack = load_module('pack_native_metal_addon', HERE / 'pack-native-metal-addon.py')
    base = args.addon.read_bytes()
    firmware = args.firmware.read_bytes()
    try:
        files, addon = stage_firmware(base, firmware, pack)
    except ValueError as error:
        raise SystemExit(str(error))

    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    (output / 'gpuaddon.bin').write_bytes(addon)
    report = {
        'base_addon_sha256': sha256(base),
        'addon_sha256': sha256(addon),
        'addon_bytes': len(addon),
        'addon_entries': len(files),
        'firmware_name': FIRMWARE_NAME,
        'firmware_bytes': len(firmware),
        'firmware_sha256': sha256(firmware),
        # Total addon growth (entry header, name area, padding and zlib payload).
        'addon_growth_bytes': len(addon) - len(base),
        # Pure zlib level 9 payload length of the firmware only.
        'firmware_zlib_bytes': len(zlib.compress(firmware, 9)),
        'files': [{'name': name, 'mode': oct(mode), 'bytes': len(data)} for name, mode, data in files],
    }
    (output / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps({key: value for key, value in report.items() if key != 'files'}, indent=2))


if __name__ == '__main__':
    main()
