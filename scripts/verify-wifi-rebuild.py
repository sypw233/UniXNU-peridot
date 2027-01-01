#!/usr/bin/env python3
"""Check the macOS Wi-Fi rebuild output reports and files.

Expected layout under --work:

  wifi-userspace/   output of build-peridot-wifi-userspace.py
  xpc-macos-raw/    output of build-wifi-launchd-cache-macos.py
  xpc-normalized/   output of build-icon-service-cache.py --apple-cache
  out/              output of pack-icon-service-xpc.py
"""
import argparse
import hashlib
import importlib.util
import json
import plistlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
WIFI_JOB = 'org.unixnu.wifi.supplicant'
WIFI_KEY = '/System/Library/LaunchDaemons/' + WIFI_JOB + '.plist'
WIFI_PLIST = WIFI_JOB + '.plist'
WIFI_FILES = (
    ('wifi-bin/unixnu-wpa_supplicant', 0o755),
    ('etc/wifi/wpa_supplicant.conf', 0o644),
    ('daemons/' + WIFI_PLIST, 0o644),
)


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def read_json(path):
    if not path.is_file():
        raise SystemExit('missing report: ' + str(path))
    return json.loads(path.read_text())


def require(condition, message):
    if not condition:
        raise SystemExit(message)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, default=Path('work'))
    args = parser.parse_args()
    work = args.work.resolve()
    icon = load_module('build_icon_service_cache', HERE / 'build-icon-service-cache.py')
    pack = load_module('pack_native_metal_addon', HERE / 'pack-native-metal-addon.py')
    wifi_module = load_module('build_peridot_wifi_userspace', HERE / 'build-peridot-wifi-userspace.py')

    wifi = work / 'wifi-userspace'
    wifi_report = read_json(wifi / 'report.json')
    wifi_signature = wifi_report.get('signature', {})
    require(wifi_report.get('built') is True, 'wifi report does not record a build')
    require(wifi_report.get('identifier') == WIFI_JOB, 'wifi report identifier mismatch')
    wifi_binary = wifi / 'bin/unixnu-wpa_supplicant'
    require(wifi_binary.is_file(), 'missing staged wifi binary: bin/unixnu-wpa_supplicant')
    parsed_wifi = wifi_module.signature_details(wifi_binary)
    require(wifi_report.get('sha256') == sha256(wifi_binary.read_bytes()),
            'wifi report SHA256 differs from staged binary')
    require(wifi_report.get('bytes') == wifi_binary.stat().st_size,
            'wifi report length differs from staged binary')
    require(wifi_report.get('cdhash') == parsed_wifi['cdhash'],
            'wifi report CDHash differs from parsed binary')
    require(parsed_wifi['identifier'] == WIFI_JOB, 'staged supplicant identifier mismatch')
    for field in ('cdhash', 'identifier', 'code_directory_version', 'flags', 'flags_names',
                  'adhoc', 'linker_signed', 'page_size', 'page_hashes', 'page_hashes_verified',
                  'special_slots', 'entitlements_present', 'entitlements', 'entitlements_no_container',
                  'entitlements_blob_sha256', 'entitlements_der_present', 'entitlements_der_sha256',
                  'requirements_present', 'requirements_magic', 'requirements_bytes',
                  'requirements_sha256', 'signature_slots'):
        require(wifi_signature.get(field) == parsed_wifi.get(field),
                'wifi report signature field differs from parsed binary: ' + field)
    require(wifi_report.get('apple_codesign_verified') is True, 'wifi report lacks Apple codesign verification')
    require(wifi_signature.get('identifier') == WIFI_JOB, 'wifi signature identifier mismatch')
    require(wifi_signature.get('cdhash') == wifi_report.get('cdhash'), 'wifi signature CDHash mismatch')
    require(wifi_signature.get('adhoc') is True, 'wifi signature is not ad-hoc')
    require(wifi_signature.get('linker_signed') is False, 'wifi signature is linker-signed')
    require(wifi_signature.get('entitlements_no_container') is True, 'wifi signature lacks no-container')
    require(wifi_signature.get('requirements_present') is True, 'wifi signature lacks requirements')
    require(wifi_signature.get('requirements_magic') in ('0xfade0c00', '0xfade0c01'),
            'wifi signature requirements magic is outside 0xfade0c00/0xfade0c01')
    require(wifi_signature.get('page_hashes_verified') is True, 'wifi page hashes were not verified')
    require(wifi_signature.get('codesign_tool') == '/usr/bin/codesign', 'wifi codesign tool mismatch')
    require(wifi_signature.get('codesign_verify_rc') == 0, 'wifi codesign verify did not succeed')
    for field in ('codesign_display_output', 'codesign_verify_output'):
        text = wifi_signature.get(field) or ''
        require('/Users/' not in text and '/private/var/folders/' not in text and 'work/signed' not in text,
                'wifi codesign output leaks a host path: ' + field)
    for addon_name, _ in WIFI_FILES:
        staged_name = addon_name.replace('wifi-bin/', 'bin/', 1)
        path = wifi / staged_name
        require(path.is_file(), 'missing staged wifi file: ' + staged_name)
        require(wifi_report.get('files', {}).get(staged_name) == sha256(path.read_bytes()),
                'staged wifi file differs from report: ' + staged_name)

    raw = work / 'xpc-macos-raw'
    raw_report = read_json(raw / 'report.json')
    raw_data = (raw / 'launchd.plist').read_bytes()
    raw_sig = (raw / 'launchd.plist.sig').read_bytes()
    raw_apple = (raw / 'apple-cache-report.json').read_bytes()
    raw_cache = (raw / 'cache-report.json').read_bytes()
    require(raw_data[:8] == b'bplist00', 'raw Apple cache is not binary1')
    require(raw_report.get('serializer') == 'Apple /usr/bin/plutil binary1', 'raw cache serializer mismatch')
    require(raw_report.get('apple_libxpc_verified') is True, 'raw cache lacks Apple libxpc verification')
    require(raw_report.get('apple_codesign_verified') is True, 'raw cache lacks Apple codesign verification')
    require(raw_report.get('other_entries_unchanged') is True, 'raw cache did not confirm other entries unchanged')
    require(raw_report.get('intermediate_only') is False, 'raw Apple cache is marked intermediate_only')
    require(raw_report.get('added_jobs') == [WIFI_KEY], 'raw cache added_jobs is not exactly the supplicant job')
    require(raw_report.get('extra_plists') == [WIFI_PLIST], 'raw cache extra_plists is not exactly the supplicant plist')
    require(raw_report.get('apple_cache_report_sha256') == sha256(raw_apple),
            'raw cache apple report hash mismatch')
    require(raw_apple == raw_cache, 'raw cache apple-cache-report.json differs from cache-report.json')
    require(raw_report.get('output_sha256') == sha256(raw_data), 'raw cache output hash mismatch')
    require(raw_report.get('output_bytes') == len(raw_data), 'raw cache output length mismatch')
    require(raw_report.get('detached_signature_sha256') == sha256(raw_sig), 'raw cache signature hash mismatch')
    require(raw_report.get('cdhash') == icon.verify_signature(raw_data, raw_sig), 'raw cache CDHash mismatch')
    raw_plist = plistlib.loads(raw_data)
    wifi_job = plistlib.loads((wifi / 'daemons' / WIFI_PLIST).read_bytes())
    require(raw_plist.get('LaunchDaemons', {}).get(WIFI_KEY) == wifi_job, 'raw cache wifi job mismatch')

    norm = work / 'xpc-normalized'
    norm_report = read_json(norm / 'report.json')
    norm_data = (norm / 'launchd.plist').read_bytes()
    norm_sig = (norm / 'launchd.plist.sig').read_bytes()
    norm_apple = (norm / 'apple-cache-report.json').read_bytes()
    require(norm_data == raw_data and norm_sig == raw_sig, 'normalized cache differs from raw Apple cache')
    require(norm_report.get('serializer') == 'Apple /usr/bin/plutil binary1', 'normalized cache serializer mismatch')
    require(norm_report.get('apple_libxpc_verified') is True, 'normalized cache lacks Apple libxpc verification')
    require(norm_report.get('apple_codesign_verified') is True, 'normalized cache lacks Apple codesign verification')
    require(norm_report.get('other_entries_unchanged') is True, 'normalized cache did not confirm other entries unchanged')
    require(norm_report.get('intermediate_only') is False, 'normalized cache is marked intermediate_only')
    require(norm_report.get('added_jobs') == [WIFI_KEY], 'normalized cache added_jobs is not exact')
    require(norm_report.get('extra_plists') == [WIFI_PLIST], 'normalized cache extra_plists is not exact')
    require(norm_report.get('apple_cache_report_sha256') == sha256(norm_apple),
            'normalized cache apple report hash mismatch')
    require(norm_apple == raw_apple, 'normalized apple report differs from raw apple report')
    require(norm_report.get('cdhash') == raw_report.get('cdhash'), 'normalized cache CDHash differs from raw')
    require(norm_report.get('output_sha256') == sha256(norm_data), 'normalized cache output hash mismatch')
    require(norm_report.get('detached_signature_sha256') == sha256(norm_sig), 'normalized signature hash mismatch')

    out = work / 'out'
    out_report = read_json(out / 'report.json')
    addon_bytes = (out / 'gpuaddon.bin').read_bytes()
    trust_bytes = (out / 'owner-trust.bundle').read_bytes()
    entries = pack.read_addon(addon_bytes)
    require(len(entries) == 12, 'packed addon entry count is not 12')
    require(out_report.get('addon_entries') == 12, 'pack report entry count is not 12')
    require(out_report.get('addon_sha256') == sha256(addon_bytes), 'pack report addon hash mismatch')
    require(out_report.get('owner_trust_sha256') == sha256(trust_bytes), 'pack report trust hash mismatch')
    require(out_report.get('owner_trust_modules') == 3, 'pack report trust module count is not 3')
    require(out_report.get('wifi_supplicant_trust_flags') == '02000500', 'pack report wifi trust flags mismatch')
    require(out_report.get('wifi_supplicant_cdhash') == wifi_report.get('cdhash'), 'pack report wifi CDHash mismatch')
    require(out_report.get('icon_service_cdhash') == norm_report.get('cdhash'), 'pack report cache CDHash mismatch')
    require(out_report.get('xpc_apple_libxpc_verified') is True, 'pack report cache lacks Apple libxpc flag')
    require(out_report.get('xpc_apple_codesign_verified') is True, 'pack report cache lacks Apple codesign flag')
    require(out_report.get('wifi_supplicant_apple_codesign_verified') is True, 'pack report lacks wifi codesign flag')
    require(out_report.get('wifi_supplicant_requirements_present') is True, 'pack report lacks wifi requirements flag')
    if 'wifi_supplicant_requirements_magic' in out_report:
        require(out_report.get('wifi_supplicant_requirements_magic') in ('0xfade0c00', '0xfade0c01'),
                'pack report wifi requirements magic is outside 0xfade0c00/0xfade0c01')
        require(out_report.get('wifi_supplicant_requirements_magic') == parsed_wifi.get('requirements_magic'),
                'pack report wifi requirements magic differs from parsed binary')
    require(out_report.get('wifi_supplicant_requirements_sha256') == parsed_wifi.get('requirements_sha256'),
            'pack report wifi requirements hash differs from parsed binary')
    require(out_report.get('xpc_apple_cache_report_sha256') == norm_report.get('apple_cache_report_sha256'),
            'pack report Apple cache report hash mismatch')
    by_name = {name: (mode, data) for name, mode, data in entries}
    for name, mode in WIFI_FILES:
        require(name in by_name, 'packed addon lacks ' + name)
        require(by_name[name][0] == mode, 'packed addon mode mismatch: ' + name)
        require(by_name[name][1] == (wifi / name.replace('wifi-bin/', 'bin/', 1)).read_bytes(),
                'packed addon content differs from wifi staging: ' + name)
    require(by_name['xpc/launchd.plist'][0] == 0o644, 'packed xpc plist mode mismatch')
    require(by_name['xpc/launchd.plist'][1] == norm_data, 'packed xpc plist differs from normalized cache')
    require(by_name['xpc/launchd.plist.sig'][1] == norm_sig, 'packed xpc signature differs from normalized cache')
    added = set(out_report.get('owner_trust_added_hashes', []))
    require(out_report.get('wifi_supplicant_cdhash') in added, 'owner trust added list lacks wifi CDHash')
    require(out_report.get('icon_service_cdhash') in added, 'owner trust added list lacks cache CDHash')
    modules = pack.trust_modules(trust_bytes)
    owner_entries = dict(pack.validate_trust_entries(modules[2]))
    wifi_hash = bytes.fromhex(out_report['wifi_supplicant_cdhash'])
    cache_hash = bytes.fromhex(out_report['icon_service_cdhash'])
    require(owner_entries.get(wifi_hash) == bytes([2, 0, 5, 0]), 'owner trust wifi flags are not [2,0,5,0]')
    require(owner_entries.get(cache_hash) == bytes([2, 0, 0, 0]), 'owner trust cache flags are not [2,0,0,0]')
    print(json.dumps({
        'verified': True,
        'wifi_cdhash': wifi_report.get('cdhash'),
        'cache_cdhash': norm_report.get('cdhash'),
        'addon_sha256': out_report.get('addon_sha256'),
        'owner_trust_sha256': out_report.get('owner_trust_sha256'),
        'addon_entries': len(entries),
        'owner_trust_entries': len(owner_entries),
    }, indent=2))


if __name__ == '__main__':
    main()
