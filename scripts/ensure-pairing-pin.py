#!/usr/bin/env python3
"""Install pinned restored pairings into the work kernel map before prelink.

The aligned fileset keeps restored pairs beyond a plain matcher run (9541
functions / 799 data at matcher 11). emit_prelink reuses kernel.map.json when
inputs and matcher_signature match. A normal rebuild that rematches first
overwrites that map with ~8520/589 and can stub ApplePMGR again.

This script copies the pin map over the work map when the current native
kernel and kernelcache still match the pin inputs, so the next prelink keeps
the restored pairs. It also refreshes the device artifact map copy.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

PIN_DIR = Path('/home/sypw/.cache/peridot27/helpers/pairing-pin')
V57AP_PIN_DIR = Path('/home/sypw/.cache/peridot27/helpers/pairing-pin-v57ap')
V57AP_KC_SHA256 = '349c4692a6a85df0d396681f28d2d48dc04b95c6d60df0f94d84501e3d0c57e3'
HELPER_MAP = Path('/home/sypw/.cache/peridot27/helpers/aligned-kernel.map.json')
V57AP_HELPER_MAP = Path('/home/sypw/.cache/peridot27/helpers/aligned-kernel-v57ap.map.json')
DEFAULT_WORK_MAP = Path(
    '/home/sypw/.cache/peridot27/port/out/peridot/ios-27.0.1-24A446/peridot/kernel/kernel.map.json'
)
DEFAULT_NATIVE = Path(
    '/home/sypw/.cache/peridot27/port/out/peridot/ios-27.0.1-24A446/peridot/tree/build/xnu/'
    'ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf'
)
DEFAULT_KC = Path('/home/sypw/.cache/peridot27/port/out/ipsw/24A446/kernelcache.decompressed')
DEVICE_ART = Path(
    '/mnt/f/other_project/UniXNU-peridot/out/artifacts/driver-fileset/kernel/peridot-ios27-kernel.map.json'
)
PORT_ART = Path(
    '/home/sypw/.cache/peridot27/port/out/artifacts/driver-fileset/kernel/peridot-ios27-kernel.map.json'
)


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def pin_map_path(pin_dir: Path) -> Path:
    for name in ('aligned-kernel.map.json', 'artifact-peridot-ios27-kernel.map.json'):
        candidate = pin_dir / name
        if candidate.is_file():
            return candidate
    raise SystemExit(f'pin map missing under {pin_dir}')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work-map', type=Path, default=DEFAULT_WORK_MAP)
    parser.add_argument('--native', type=Path, default=DEFAULT_NATIVE)
    parser.add_argument('--kernelcache', type=Path, default=DEFAULT_KC)
    parser.add_argument('--pin-dir', type=Path,
                        default=Path(os.environ['PERIDOT_PIN_DIR']) if os.environ.get('PERIDOT_PIN_DIR') else None)
    parser.add_argument('--helper-map', type=Path,
                        default=Path(os.environ['PERIDOT_HELPER_MAP']) if os.environ.get('PERIDOT_HELPER_MAP') else None)
    parser.add_argument('--allow-mismatch', action='store_true',
                        help='leave the work map alone when pin inputs do not match')
    parser.add_argument('--check-only', action='store_true',
                        help='report status without writing')
    args = parser.parse_args()

    if not args.native.is_file():
        raise SystemExit(f'native kernel missing: {args.native}')
    if not args.kernelcache.is_file():
        raise SystemExit(f'kernelcache missing: {args.kernelcache}')
    kc_digest = sha256(args.kernelcache)
    is_v57ap = kc_digest == V57AP_KC_SHA256 or 'v57ap' in str(args.work_map).lower()
    if args.pin_dir is None:
        args.pin_dir = V57AP_PIN_DIR if is_v57ap and V57AP_PIN_DIR.is_dir() else PIN_DIR
    if args.helper_map is None:
        args.helper_map = V57AP_HELPER_MAP if is_v57ap else HELPER_MAP

    src = pin_map_path(args.pin_dir)
    payload = json.loads(src.read_text())
    inputs = payload.get('inputs') or {}
    if not args.native.is_file():
        raise SystemExit(f'native kernel missing: {args.native}')
    if not args.kernelcache.is_file():
        raise SystemExit(f'kernelcache missing: {args.kernelcache}')

    expected = {
        'kernelcache_sha256': sha256(args.kernelcache),
        'native_sha256': sha256(args.native),
        'entry': 'com.apple.kernel',
    }
    print('pin', src)
    print('pin_sha256', sha256(src))
    print('pin_functions', len(payload.get('functions', {})),
          'pin_data', len(payload.get('data', {})))
    print('pin_matcher_version', payload.get('matcher_version'))
    print('expected_inputs', expected)
    print('pin_inputs', inputs)

    if inputs != expected:
        print('pin inputs changed; rebasing pin from current fresh work map')
        repair = Path('/mnt/f/other_project/UniXNU-peridot/scripts/repair-pairing-map.py')
        tree = args.native.parents[4]
        reference = tree / 'build/xnu/fileset-reference/mach.release.bcm2837.unstripped.noctf'
        matcher = tree / 'kits/XnuPrelink/fileset_match.py'
        if not args.check_only and repair.is_file() and reference.is_file() and matcher.is_file():
            fresh = args.work_map
            fresh_inputs = None
            if fresh.is_file():
                fresh_inputs = (json.loads(fresh.read_text()).get('inputs') or {})
            temporary = None
            if fresh_inputs != expected:
                temporary = args.work_map.with_suffix('.fresh.json')
                fresh = temporary
                subprocess.run([
                    sys.executable, str(matcher),
                    '--entry', 'com.apple.kernel',
                    '--reference-kernel', str(reference),
                    '--out', str(fresh),
                    str(args.kernelcache), str(args.native),
                ], check=True)
            try:
                subprocess.run([
                    sys.executable, str(repair),
                    '--pin', str(src),
                    '--fresh', str(fresh),
                    '--native', str(args.native),
                    '--kernelcache', str(args.kernelcache),
                    '--reference', str(reference),
                    '--apply',
                ], check=True)
            finally:
                if temporary is not None:
                    temporary.unlink(missing_ok=True)
            payload = json.loads(src.read_text())
            inputs = payload.get('inputs') or {}
            if inputs != expected:
                raise SystemExit('pairing pin auto-repair did not produce matching inputs')
            print('auto-repaired pin', sha256(src),
                  len(payload.get('functions', {})), len(payload.get('data', {})))
        else:
            message = ('pairing pin inputs do not match current native/kernelcache; '
                       'refusing to install a stale map that emit_prelink would reject')
            if args.allow_mismatch:
                print('MISMATCH allow_mismatch=1; work map unchanged')
                print(message)
                return 0
            raise SystemExit(message)

    before = None
    if args.work_map.is_file():
        before = json.loads(args.work_map.read_text())
        print('work_before_functions', len(before.get('functions', {})),
              'work_before_data', len(before.get('data', {})))

    if args.check_only:
        print('check_only: would install pin into', args.work_map)
        return 0

    args.work_map.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, args.work_map)
    shutil.copy2(src, args.helper_map)
    for art in (DEVICE_ART, PORT_ART):
        art.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, art)

    after = json.loads(args.work_map.read_text())
    print('installed', args.work_map)
    print('work_after_functions', len(after.get('functions', {})),
          'work_after_data', len(after.get('data', {})))
    print('artifact_device', DEVICE_ART)
    print('artifact_port', PORT_ART)
    if before is not None:
        print('functions_delta',
              len(after.get('functions', {})) - len(before.get('functions', {})),
              'data_delta',
              len(after.get('data', {})) - len(before.get('data', {})))
    return 0


if __name__ == '__main__':
    sys.exit(main())
