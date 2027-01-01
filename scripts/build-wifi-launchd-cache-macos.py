#!/usr/bin/env python3
"""Build the launchd cache with the owner Wi-Fi job using Apple's real consumers.

This script must run on macOS.  It calls the device cache builder to preserve
every original launchd job, converts the result to Apple binary1 with
``/usr/bin/plutil``, parses it with ``/usr/lib/system/libxpc.dylib``, signs it
detached with ``/usr/bin/codesign`` and verifies the signature with Apple
codesign.  The resulting directory contains ``launchd.plist``,
``launchd.plist.sig``, ``report.json``, ``cache-report.json`` and
``apple-cache-report.json``.  The Apple report is passed to
``build-icon-service-cache.py --apple-cache`` as the normalization step before
``pack-icon-service-xpc.py``; all three commands run on the same macOS host.
"""
import argparse
import copy
import ctypes
import hashlib
import importlib.util
import json
import platform
import plistlib
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
WIFI_JOB = 'org.unixnu.wifi.supplicant'
WIFI_KEY = '/System/Library/LaunchDaemons/' + WIFI_JOB + '.plist'
PLUTIL = Path('/usr/bin/plutil')
CODESIGN = Path('/usr/bin/codesign')
LIBXPC = Path('/usr/lib/system/libxpc.dylib')


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--core', type=Path, required=True)
    parser.add_argument('--device', type=Path, default=HERE.parent)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--signature', type=Path, required=True)
    parser.add_argument('--extra-plist', type=Path, action='append', default=[],
                        help='owner launchd plist to merge; repeatable')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()

    if platform.system() != 'Darwin':
        raise SystemExit('requires macOS with Apple /usr/bin/plutil, /usr/bin/codesign and libxpc')
    for path in (PLUTIL, CODESIGN):
        if not path.is_file():
            raise SystemExit('missing Apple tool: ' + str(path))
    if not args.extra_plist:
        raise SystemExit('at least one --extra-plist is required')
    extra_plists = [path.resolve() for path in args.extra_plist]
    expected_added = ['/System/Library/LaunchDaemons/' + path.name
                      for path in sorted(extra_plists, key=lambda item: item.name)]
    if WIFI_KEY not in expected_added:
        raise SystemExit('the Wi-Fi supplicant plist is required')
    for path in extra_plists:
        if not path.is_file():
            raise SystemExit('missing owner plist: ' + str(path))

    device = args.device.resolve()
    cache = load_module('build_icon_service_cache', device / 'scripts/build-icon-service-cache.py')
    report = cache.build(args.core.resolve(), device, args.source.resolve(), args.signature.resolve(),
                         args.output.resolve(), extra_plists=extra_plists)
    output = args.output.resolve() / 'launchd.plist'
    subprocess.run([str(PLUTIL), '-convert', 'binary1', str(output)], check=True)
    data = output.read_bytes()
    if data[:8] != b'bplist00':
        raise SystemExit('Apple plutil did not produce a binary1 plist')
    expected = plistlib.loads(data)
    key = WIFI_KEY
    job = expected['LaunchDaemons'][key]
    program = '/usr/libexec/unixnu-wpa_supplicant'
    if job['ProgramArguments'][0] != program or sorted(report.get('added_jobs', [])) != sorted(expected_added):
        raise SystemExit('exactly the requested owner jobs are required')
    for path in extra_plists:
        added_key = '/System/Library/LaunchDaemons/' + path.name
        if expected['LaunchDaemons'][added_key] != plistlib.loads(path.read_bytes()):
            raise SystemExit('merged owner job differs from its plist: ' + path.name)
    original = plistlib.loads(args.source.read_bytes())
    reverted = copy.deepcopy(expected)
    base_key = report['job']
    base_job = original['LaunchDaemons'][base_key]
    if 'EnvironmentVariables' in base_job:
        reverted['LaunchDaemons'][base_key]['EnvironmentVariables'] = dict(base_job['EnvironmentVariables'])
    else:
        reverted['LaunchDaemons'][base_key].pop('EnvironmentVariables', None)
    for added_key in report.get('added_jobs', []):
        reverted['LaunchDaemons'].pop(added_key, None)
    if reverted != original:
        raise SystemExit('plutil conversion changed entries outside the icon service environment and owner jobs')

    try:
        xpc = ctypes.CDLL(str(LIBXPC))
    except OSError:
        xpc = ctypes.CDLL('libxpc.dylib')
    xpc.xpc_create_from_plist.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    xpc.xpc_create_from_plist.restype = ctypes.c_void_p
    xpc.xpc_dictionary_get_value.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    xpc.xpc_dictionary_get_value.restype = ctypes.c_void_p
    xpc.xpc_dictionary_get_count.argtypes = [ctypes.c_void_p]
    xpc.xpc_dictionary_get_count.restype = ctypes.c_size_t
    xpc.xpc_array_get_count.argtypes = [ctypes.c_void_p]
    xpc.xpc_array_get_count.restype = ctypes.c_size_t
    xpc.xpc_array_get_string.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    xpc.xpc_array_get_string.restype = ctypes.c_char_p
    xpc.xpc_release.argtypes = [ctypes.c_void_p]
    raw = ctypes.create_string_buffer(data)
    parsed = xpc.xpc_create_from_plist(raw, len(data))
    if not parsed:
        raise SystemExit('Apple libxpc rejected the serialized cache')
    try:
        jobs = xpc.xpc_dictionary_get_value(parsed, b'LaunchDaemons')
        if not jobs or xpc.xpc_dictionary_get_count(jobs) != len(expected['LaunchDaemons']):
            raise SystemExit('libxpc job count mismatch')
        owner = xpc.xpc_dictionary_get_value(jobs, key.encode())
        arguments = xpc.xpc_dictionary_get_value(owner, b'ProgramArguments') if owner else None
        if not arguments or xpc.xpc_array_get_count(arguments) != len(job['ProgramArguments']):
            raise SystemExit('libxpc did not preserve owner arguments')
        for index, argument in enumerate(job['ProgramArguments']):
            if xpc.xpc_array_get_string(arguments, index) != argument.encode():
                raise SystemExit('libxpc owner argument mismatch')
    finally:
        xpc.xpc_release(parsed)

    detached = output.with_suffix('.plist.sig')
    subprocess.run([str(CODESIGN), '--force', '--sign', '-', '--pagesize', '4096',
                    '--digest-algorithm', 'sha256', '--identifier', 'org.unixnu.wifi.launchd-cache',
                    '--detached', str(detached), str(output)], check=True)
    subprocess.run([str(CODESIGN), '--verify', '--strict', '--detached', str(detached), str(output)], check=True)
    report.update(
        cdhash=cache.verify_signature(data, detached.read_bytes()),
        output_sha256=hashlib.sha256(data).hexdigest(),
        output_bytes=len(data),
        detached_signature_sha256=hashlib.sha256(detached.read_bytes()).hexdigest(),
        serializer='Apple /usr/bin/plutil binary1',
        apple_libxpc_verified=True,
        apple_codesign_verified=True,
        intermediate_only=False,
        hardware_accepted=False,
    )
    apple_report = dict(report)
    apple_report.pop('apple_cache_report_sha256', None)
    apple_report_bytes = (json.dumps(apple_report, indent=2) + '\n').encode()
    apple_report_path = args.output.resolve() / 'apple-cache-report.json'
    apple_report_path.write_bytes(apple_report_bytes)
    (args.output.resolve() / 'cache-report.json').write_bytes(apple_report_bytes)
    report['apple_cache_report_sha256'] = hashlib.sha256(apple_report_bytes).hexdigest()
    (args.output.resolve() / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
