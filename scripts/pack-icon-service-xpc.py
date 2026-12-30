#!/usr/bin/env python3
"""Add the owner launchd icon-service cache to the peridot GPU addon and trust.

Takes an existing ``gpuaddon.bin`` / ``owner-trust.bundle`` pair produced by
``scripts/pack-native-metal-addon.py`` and appends

  * ``xpc/launchd.plist`` and ``xpc/launchd.plist.sig`` (from
    ``scripts/build-icon-service-cache.py``), installed to
    ``/private/var/ngpu/xpc`` and mounted over ``/System/Library/xpc`` by
    ``native_gpu_addon_mount`` stage 4, and
  * the cache's CDHash in the owner trust module (official donor modules stay
    byte for byte; the plugin/worker CDHashes already in the owner module are
    preserved).

The output keeps the NGPUADD2 format consumed by ``build-peridot-entry.py --gpu-addon``.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
OFFICIAL_TRUST_BY_DONOR = {
    'd17ap': (
        '043-69323-664.dmg.aea.trustcache',
        '043-70208-711.dmg.aea.trustcache',
    ),
    'v57ap': (
        '043-70219-666.dmg.aea.trustcache',
        '043-69319-711.dmg.aea.trustcache',
    ),
}
XPC_FILES = ('xpc/launchd.plist', 'xpc/launchd.plist.sig')


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--addon', type=Path, required=True, help='existing NGPUADD2 gpuaddon.bin')
    parser.add_argument('--owner-trust', type=Path, required=True, help='existing owner-trust.bundle')
    parser.add_argument('--xpc-dir', type=Path, required=True, help='output directory of build-icon-service-cache.py')
    parser.add_argument('--ipsw-dir', type=Path, default=HERE.parent / 'out/ipsw/24A446')
    parser.add_argument('--status', type=Path, default=HERE.parent / 'out/artifacts/driver-fileset/status.json')
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()

    pack = load_module('pack_native_metal_addon', HERE / 'pack-native-metal-addon.py')
    icon = load_module('build_icon_service_cache', HERE / 'build-icon-service-cache.py')

    xpc = []
    for name in XPC_FILES:
        path = args.xpc_dir / Path(name).name
        if not path.is_file():
            raise SystemExit('missing icon-service cache file: ' + str(path))
        xpc.append((name, 0o644, path.read_bytes()))
    cdhash = icon.verify_signature(xpc[0][2], xpc[1][2])

    files = [entry for entry in pack.read_addon(args.addon.read_bytes()) if entry[0] not in XPC_FILES]
    files.extend(xpc)
    addon = pack.pack_addon(files)
    if pack.read_addon(addon) != files:
        raise SystemExit('GPU addon readback mismatch')

    status = json.loads(args.status.read_text())
    expected = status['board']['ipsw']['sha256']
    os_profile = status['board'].get('board', {}).get('os_profile', '')
    donor = 'v57ap' if os_profile.endswith('-v57ap') else 'd17ap'
    official_trust = OFFICIAL_TRUST_BY_DONOR[donor]
    official = []
    for name in official_trust:
        raw = (args.ipsw_dir / name).read_bytes()
        if sha256(raw) != expected[name]:
            raise SystemExit('unexpected IPSW trust cache: ' + name)
        official.append(pack.im4p_payload(raw))

    modules = pack.trust_modules(args.owner_trust.read_bytes())
    if len(modules) != 3:
        raise SystemExit(f'unexpected owner trust module count: {len(modules)}')
    if modules[:2] != official:
        raise SystemExit(f'existing owner trust does not preserve the two pinned {donor} modules')
    owner_hashes = pack.validate_trust_module(modules[2])
    new_hashes = sorted(set(owner_hashes) | {bytes.fromhex(cdhash)})
    owner_trust = pack.build_owner_trust(official, [value.hex() for value in new_hashes])

    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    (output / 'gpuaddon.bin').write_bytes(addon)
    (output / 'owner-trust.bundle').write_bytes(owner_trust)
    report = {
        'base_addon_sha256': sha256(args.addon.read_bytes()),
        'base_owner_trust_sha256': sha256(args.owner_trust.read_bytes()),
        'addon_sha256': sha256(addon),
        'addon_bytes': len(addon),
        'addon_entries': len(files),
        'icon_service_cdhash': cdhash,
        'icon_service_sha256': sha256(xpc[0][2]),
        'icon_service_sig_sha256': sha256(xpc[1][2]),
        'owner_trust_sha256': sha256(owner_trust),
        'owner_trust_modules': 3,
        'owner_trust_hashes': [value.hex() for value in new_hashes],
        'owner_trust_added_hashes': [value.hex() for value in sorted(set(new_hashes) - set(owner_hashes))],
        'files': [{'name': name, 'mode': oct(mode), 'bytes': len(data)} for name, mode, data in files],
    }
    (output / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()