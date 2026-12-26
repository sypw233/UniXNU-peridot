#!/usr/bin/env python3
"""Patch an Apple-serialized launchd service cache to the peridot CPU-only icon policy.

The macOS-generated binary plist stores the two icon-service environment values as
references to one shared string object "0".  Replace only the FORCE_SOFTWARE_RENDERER
entry's value reference with an existing string "1" object (same 2-byte ref width),
so the file stays byte-for-byte the Apple plutil layout and no reserialization is
needed.  The detached .sig becomes stale by design; pair the result with
``launchd_unsecure_cache=1`` so launchd_cache_loader uses its unsecure send path.
"""
import argparse
import plistlib
from pathlib import Path

LABEL = '/System/Library/LaunchDaemons/com.apple.iconservices.iconservicesagent.plist'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('input', type=Path, help='macOS Apple-serialized launchd.plist')
    parser.add_argument('output', type=Path, help='patched launchd.plist')
    args = parser.parse_args()

    data = bytearray(args.input.read_bytes())
    if data[:8] != b'bplist00':
        raise SystemExit('input is not a binary plist')
    before = plistlib.loads(bytes(data))['LaunchDaemons'][LABEL]['EnvironmentVariables']
    if before.get('FORCE_SOFTWARE_RENDERER') != '0' or before.get('CI_ENABLE_METAL_GPU') != '0':
        raise SystemExit(f'unexpected input environment: {before}')

    # d2 = 2-entry dict, keys are CI_ENABLE_METAL_GPU and FORCE_SOFTWARE_RENDERER,
    # values are both the shared "0" object ref 0x0a4c.  Point FORCE's ref at the
    # existing "1" string object 0x0322.
    pattern = bytes.fromhex('d2 47 8b 47 8c 0a 4c 0a 4c')
    pos = data.find(pattern)
    if pos < 0 or data.find(pattern, pos + 1) >= 0:
        raise SystemExit('expected env dict pattern not found uniquely')
    if data.find(b'\x51\x31', 0) < 0:
        raise SystemExit('no existing string "1" object')
    # Confirm object 0x0322 is the ASCII string "1".
    trailer = data[-32:]
    off_size, ref_size = trailer[6], trailer[7]
    num_objects = int.from_bytes(trailer[8:16], 'big')
    table = int.from_bytes(trailer[24:32], 'big')
    if ref_size != 2 or 0x0322 >= num_objects:
        raise SystemExit('unexpected plist ref layout')
    offset = int.from_bytes(data[table + 0x322 * off_size:table + 0x323 * off_size], 'big')
    if data[offset:offset + 2] != b'\x51\x31':
        raise SystemExit('object 0x0322 is not string "1"')
    data[pos + 7:pos + 9] = bytes.fromhex('03 22')

    after = plistlib.loads(bytes(data))['LaunchDaemons'][LABEL]['EnvironmentVariables']
    if after != {'CI_ENABLE_METAL_GPU': '0', 'FORCE_SOFTWARE_RENDERER': '1'}:
        raise SystemExit(f'unexpected patched environment: {after}')
    args.output.write_bytes(data)
    print(f'patched {len(data)} bytes -> {args.output}: {after}')


if __name__ == '__main__':
    main()