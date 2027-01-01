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
    preserved), and
  * with ``--wifi-dir`` (output of ``scripts/build-peridot-wifi-userspace.py``):
    ``wifi-bin/unixnu-wpa_supplicant``, ``etc/wifi/wpa_supplicant.conf`` and
    ``daemons/org.unixnu.wifi.supplicant.plist``, plus the supplicant CDHash
    with owner role 5 in the owner trust module.

Before packing, this script requires and independently checks:

  * the cache report's SHA256/CDHash and, when Wi-Fi is present, the macOS
    provenance recorded by ``build-wifi-launchd-cache-macos.py`` and
    normalized through ``build-icon-service-cache.py --apple-cache``
    (``Apple /usr/bin/plutil binary1``, ``apple_libxpc_verified`` and
    ``apple_codesign_verified``, plus the SHA256 of
    ``apple-cache-report.json``);
  * the staged supplicant's embedded CodeDirectory identifier
    ``org.unixnu.wifi.supplicant``, ad-hoc/non-linker-signed flags,
    ``com.apple.private.security.no-container`` entitlement, requirements blob,
    and all page hashes;
  * a fresh run of Apple ``/usr/bin/codesign --verify --strict`` on the current
    host for the staged supplicant; packing must therefore run on the same
    macOS host (the script checks that command's exit status and the parsed
    ``Identifier``/``Signature``/entitlement fields, not the textual
    ``valid on disk`` or ``satisfies its Designated Requirement`` phrases).

The output keeps the NGPUADD2 format consumed by ``build-peridot-entry.py --gpu-addon``.
"""
import argparse
import hashlib
import importlib.util
import json
import plistlib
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
WIFI_JOB = 'org.unixnu.wifi.supplicant'
WIFI_JOB_KEY = '/System/Library/LaunchDaemons/' + WIFI_JOB + '.plist'
WIFI_ADDON_FILES = (
    ('wifi-bin/unixnu-wpa_supplicant', 'bin/unixnu-wpa_supplicant', 0o755),
    ('etc/wifi/wpa_supplicant.conf', 'etc/wifi/wpa_supplicant.conf', 0o644),
    ('daemons/' + WIFI_JOB + '.plist', 'daemons/' + WIFI_JOB + '.plist', 0o644),
)
WIFI_TRUST_FLAGS = bytes([2, 0, 5, 0])
SIGNATURE_REPORT_FIELDS = (
    'cdhash', 'identifier', 'code_directory_version', 'flags', 'adhoc',
    'linker_signed', 'page_hashes_verified', 'entitlements_present',
    'entitlements', 'entitlements_no_container', 'entitlements_blob_sha256',
    'requirements_present', 'requirements_magic', 'requirements_bytes',
    'requirements_sha256', 'signature_slots',
)


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def require(condition, message):
    if not condition:
        raise SystemExit(message)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--addon', type=Path, required=True, help='existing NGPUADD2 gpuaddon.bin')
    parser.add_argument('--owner-trust', type=Path, required=True, help='existing owner-trust.bundle')
    parser.add_argument('--xpc-dir', type=Path, required=True, help='output directory of build-icon-service-cache.py')
    parser.add_argument('--wifi-dir', type=Path,
                        help='output directory of build-peridot-wifi-userspace.py')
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

    xpc_report_path = args.xpc_dir / 'report.json'
    require(xpc_report_path.is_file(), 'missing icon-service cache report: ' + str(xpc_report_path))
    xpc_report = json.loads(xpc_report_path.read_text())
    require(xpc_report.get('output_sha256') == sha256(xpc[0][2]),
            'icon-service cache bytes differ from report.json output_sha256')
    require(xpc_report.get('output_bytes') == len(xpc[0][2]),
            'icon-service cache length differs from report.json output_bytes')
    require(xpc_report.get('detached_signature_sha256') == sha256(xpc[1][2]),
            'icon-service detached signature differs from report.json')
    require(xpc_report.get('cdhash') == cdhash,
            'icon-service CDHash differs from report.json')

    wifi = []
    wifi_cdhash = None
    wifi_report = None
    wifi_signature = None
    wifi_codesign = None
    if args.wifi_dir is not None:
        wifi_module = load_module('build_peridot_wifi_userspace', HERE / 'build-peridot-wifi-userspace.py')
        wifi_root = args.wifi_dir.resolve()
        wifi_report = json.loads((wifi_root / 'report.json').read_text())
        binary_path = wifi_root / 'bin/unixnu-wpa_supplicant'
        binary = binary_path.read_bytes()
        wifi_signature = wifi_module.signature_details(binary_path)
        wifi_codesign = wifi_module.run_apple_codesign(binary_path, '/usr/bin/codesign')
        wifi_cdhash = wifi_signature['cdhash']
        require(wifi_report.get('built') is True, 'supplicant report does not record a staged build')
        require(wifi_report.get('cdhash') == wifi_cdhash, 'staged supplicant CDHash differs from report.json')
        require(wifi_report.get('sha256') == sha256(binary), 'staged supplicant bytes differ from report.json')
        require(wifi_report.get('bytes') == len(binary), 'staged supplicant length differs from report.json')
        require(wifi_report.get('identifier') == WIFI_JOB, 'supplicant report identifier is not ' + WIFI_JOB)
        require(wifi_signature['identifier'] == WIFI_JOB,
                'supplicant CodeDirectory identifier is ' + repr(wifi_signature['identifier']))
        require(wifi_signature['adhoc'] is True, 'supplicant is not ad-hoc signed')
        require(wifi_signature['linker_signed'] is False, 'supplicant is linker-signed; Apple codesign is required')
        require(wifi_signature['entitlements_no_container'] is True,
                'supplicant lacks com.apple.private.security.no-container entitlement')
        require(wifi_signature['requirements_present'] is True, 'supplicant lacks requirements blob')
        require(wifi_signature.get('requirements_magic') in ('0xfade0c00', '0xfade0c01'),
                'supplicant requirements magic is outside 0xfade0c00/0xfade0c01')
        require(wifi_signature['page_hashes_verified'] is True, 'supplicant page hashes were not verified')
        report_signature = wifi_report.get('signature')
        require(isinstance(report_signature, dict), 'supplicant report lacks signature details')
        for field in SIGNATURE_REPORT_FIELDS:
            require(report_signature.get(field) == wifi_signature.get(field),
                    'supplicant report signature field differs from binary: ' + field)
        require(wifi_report.get('apple_codesign_verified') is True and
                report_signature.get('apple_codesign_verified') is True,
                'supplicant report does not record Apple codesign verification')
        require(report_signature.get('codesign_tool') == '/usr/bin/codesign' and
                report_signature.get('codesign_verify_rc') == 0,
                'supplicant report lacks a successful /usr/bin/codesign verification record')
        require(wifi_codesign['apple_codesign_verified'] is True,
                'supplicant must be verified now with Apple /usr/bin/codesign --verify --strict')
        wifi_job = plistlib.loads((wifi_root / 'daemons' / (WIFI_JOB + '.plist')).read_bytes())
        if wifi_job.get('Label') != WIFI_JOB or wifi_job.get('ProgramArguments', [None])[0] != '/usr/libexec/unixnu-wpa_supplicant':
            raise SystemExit('unexpected Wi-Fi supplicant launchd job')
        cache = plistlib.loads(xpc[0][2])
        if cache.get('LaunchDaemons', {}).get(WIFI_JOB_KEY) != wifi_job:
            raise SystemExit('launchd cache was not built with --extra-plist ' + WIFI_JOB + '.plist')
        require(xpc_report.get('serializer') == 'Apple /usr/bin/plutil binary1',
                'launchd cache serializer is not Apple /usr/bin/plutil binary1')
        require(xpc_report.get('apple_libxpc_verified') is True,
                'launchd cache lacks Apple libxpc verification')
        require(xpc_report.get('apple_codesign_verified') is True,
                'launchd cache lacks Apple codesign verification')
        require(xpc_report.get('other_entries_unchanged') is True,
                'launchd cache report does not confirm other entries unchanged')
        require(sorted(xpc_report.get('added_jobs', [])) == [WIFI_JOB_KEY],
                'launchd cache report must list exactly the supplicant job as added')
        require(xpc_report.get('extra_plists') == ['org.unixnu.wifi.supplicant.plist'],
                'launchd cache report must list exactly the supplicant plist')
        apple_report_path = args.xpc_dir / 'apple-cache-report.json'
        require(apple_report_path.is_file(), 'missing Apple cache report: ' + str(apple_report_path))
        apple_report_bytes = apple_report_path.read_bytes()
        require(xpc_report.get('apple_cache_report_sha256') == sha256(apple_report_bytes),
                'Apple cache report hash differs from report.json')
        apple_report = json.loads(apple_report_bytes)
        require(apple_report.get('serializer') == 'Apple /usr/bin/plutil binary1' and
                apple_report.get('apple_libxpc_verified') is True and
                apple_report.get('apple_codesign_verified') is True and
                apple_report.get('output_sha256') == sha256(xpc[0][2]) and
                apple_report.get('detached_signature_sha256') == sha256(xpc[1][2]) and
                apple_report.get('cdhash') == cdhash,
                'Apple cache report does not match the staged launchd cache')
        for name, source, mode in WIFI_ADDON_FILES:
            path = wifi_root / source
            if not path.is_file():
                raise SystemExit('missing Wi-Fi userspace file: ' + str(path))
            wifi.append((name, mode, path.read_bytes()))
        conf = (wifi_root / 'etc/wifi/wpa_supplicant.conf').read_text()
        if 'ap_scan=1' not in conf:
            raise SystemExit('unexpected wpa_supplicant.conf')

    remove_names = set(XPC_FILES) | {name for name, _, _ in WIFI_ADDON_FILES}
    files = [entry for entry in pack.read_addon(args.addon.read_bytes()) if entry[0] not in remove_names]
    files.extend(xpc)
    files.extend(wifi)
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
    owner_entries = pack.validate_trust_entries(modules[2])
    owner_hashes = [value for value, _ in owner_entries]
    merged_entries = {value: flags for value, flags in owner_entries}
    cache_value = bytes.fromhex(cdhash)
    if cache_value in merged_entries and merged_entries[cache_value] != bytes([2, 0, 0, 0]):
        raise SystemExit('existing owner trust entry for the cache has unexpected flags')
    merged_entries[cache_value] = bytes([2, 0, 0, 0])
    if wifi_cdhash is not None:
        wifi_value = bytes.fromhex(wifi_cdhash)
        if wifi_value in merged_entries and merged_entries[wifi_value] != WIFI_TRUST_FLAGS:
            raise SystemExit('existing owner trust entry for the supplicant has unexpected flags')
        merged_entries[wifi_value] = WIFI_TRUST_FLAGS
    owner_trust = pack.build_owner_trust_entries(official, sorted(merged_entries.items()))
    new_hashes = sorted(merged_entries)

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
        'xpc_cache_serializer': xpc_report.get('serializer'),
        'xpc_apple_libxpc_verified': xpc_report.get('apple_libxpc_verified') is True,
        'xpc_apple_codesign_verified': xpc_report.get('apple_codesign_verified') is True,
        'xpc_apple_cache_report_sha256': xpc_report.get('apple_cache_report_sha256'),
        'xpc_cache_added_jobs': xpc_report.get('added_jobs'),
        'owner_trust_sha256': sha256(owner_trust),
        'owner_trust_modules': 3,
        'owner_trust_hashes': [value.hex() for value in new_hashes],
        'owner_trust_added_hashes': [value.hex() for value in sorted(set(new_hashes) - set(owner_hashes))],
        'files': [{'name': name, 'mode': oct(mode), 'bytes': len(data)} for name, mode, data in files],
    }
    if wifi_cdhash is not None:
        report.update(
            wifi_supplicant_cdhash=wifi_cdhash,
            wifi_supplicant_sha256=sha256(binary),
            wifi_supplicant_identifier=wifi_signature['identifier'],
            wifi_supplicant_signature_flags=wifi_signature['flags'],
            wifi_supplicant_adhoc=wifi_signature['adhoc'],
            wifi_supplicant_linker_signed=wifi_signature['linker_signed'],
            wifi_supplicant_entitlements_no_container=wifi_signature['entitlements_no_container'],
            wifi_supplicant_entitlements_sha256=wifi_signature['entitlements_blob_sha256'],
            wifi_supplicant_requirements_present=wifi_signature['requirements_present'],
            wifi_supplicant_requirements_magic=wifi_signature['requirements_magic'],
            wifi_supplicant_requirements_sha256=wifi_signature['requirements_sha256'],
            wifi_supplicant_apple_codesign_verified=wifi_codesign['apple_codesign_verified'],
            wifi_supplicant_codesign_verify_rc=wifi_codesign['codesign_verify_rc'],
            wifi_supplicant_trust_flags=WIFI_TRUST_FLAGS.hex(),
            wifi_job=WIFI_JOB_KEY,
            wifi_report_cdhash=wifi_report.get('cdhash'),
        )
    (output / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
