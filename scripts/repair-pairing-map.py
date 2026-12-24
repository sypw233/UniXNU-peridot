#!/usr/bin/env python3
"""Rebuild a pinned fileset pairing map for a rebuilt native kernel.

The original kernelcache and its fileset addresses are stable, while a
native rebuild can move code and data.  Use the current fileset matcher for
all common keys, then carry over pin-only entries only when their evidence
can be checked against the current native image.
"""
from __future__ import annotations

import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
import hashlib
import json
import shutil
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / 'kits' / 'XnuPrelink'))
from kc_image import Image  # noqa: E402
from fileset_match import MATCHER_VERSION, Side, match_images, matcher_signature  # noqa: E402

PIN_DIR = Path('/home/sypw/.cache/peridot27/helpers/pairing-pin')
WORK_MAP = Path('/home/sypw/.cache/peridot27/port/out/peridot/ios-27.0.1-24A446/peridot/kernel/kernel.map.json')
HELPER_MAP = Path('/home/sypw/.cache/peridot27/helpers/aligned-kernel.map.json')
DEFAULT_NATIVE = Path(
    '/home/sypw/.cache/peridot27/port/out/peridot/ios-27.0.1-24A446/peridot/tree/build/xnu/'
    'ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf'
)
DEFAULT_KC = Path('/home/sypw/.cache/peridot27/port/out/ipsw/24A446/kernelcache.decompressed')
DEFAULT_REFERENCE = Path(
    '/home/sypw/.cache/peridot27/port/out/peridot/ios-27.0.1-24A446/peridot/tree/build/xnu/'
    'fileset-reference/mach.release.bcm2837.unstripped.noctf'
)
DEVICE_ART = Path('/mnt/f/other_project/UniXNU-peridot/out/artifacts/driver-fileset/kernel/peridot-ios27-kernel.map.json')
PORT_ART = Path('/home/sypw/.cache/peridot27/port/out/artifacts/driver-fileset/kernel/peridot-ios27-kernel.map.json')

def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _name_index(side: Side) -> dict[str, set[int]]:
    result: dict[str, set[int]] = defaultdict(set)
    for address, names in side.symbol_names.items():
        for name in names:
            result[name].add(address)
    return result


def _same_section(side: Side, address: int, expected: str | None) -> bool:
    return expected in (None, '', '?') or side.section_of(address) == expected


def _function_shape_matches(original: Side, native: Side, orig: int, candidate: int) -> bool:
    left = original.functions.get(orig)
    right = native.functions.get(candidate)
    if not left or not right:
        return False
    if left.get('digest') == right.get('digest'):
        return True
    left_checked = getattr(original, 'checked_functions', {}).get(orig)
    right_checked = getattr(native, 'checked_functions', {}).get(candidate)
    return bool(left_checked and right_checked and
                left_checked.get('digest') == right_checked.get('digest'))


def resolve_pin_function(
    orig: int,
    record: dict,
    original: Side,
    native: Side,
    names: dict[str, set[int]],
) -> tuple[int, str]:
    name = record.get('name')
    if not name:
        raise ValueError('pin-only function has no symbol name')
    addend = int(record.get('addend') or 0)
    native_starts = set(native.starts)
    candidates = {
        address + addend
        for address in names.get(name, ())
        if address + addend in native_starts and native.in_exec(address + addend)
    }
    if not candidates:
        current = int(record['native'], 16)
        if current in native_starts and native.in_exec(current):
            found_name, found_addend = native.name_at(current)
            if found_name == name and found_addend == addend:
                return current, 'old-start'
        raise ValueError(f'no current function start for {name}+{addend:#x}')
    if len(candidates) == 1:
        return next(iter(candidates)), 'name'
    shaped = {
        candidate for candidate in candidates
        if _function_shape_matches(original, native, orig, candidate)
    }
    if len(shaped) == 1:
        return next(iter(shaped)), 'shape'
    current = int(record['native'], 16)
    if current in candidates:
        return current, 'old-start'
    raise ValueError(f'ambiguous current function starts for {name}+{addend:#x}: '
                     f'{[hex(value) for value in sorted(candidates)]}')


def _cstring_sections(image: Image) -> list[dict]:
    return [
        section for section in image.sections
        if section.get('segment') in ('__TEXT', '__DATA_CONST')
        and section.get('name', '').startswith(('__cstring', '__const', '__os_log'))
        and section.get('size', 0)
    ]


def content_candidates(image: Image, text: str) -> set[int]:
    result: set[int] = set()
    variants = {text}
    stripped = text.rstrip('\r\n')
    if stripped:
        variants.add(stripped)
    for section in _cstring_sections(image):
        try:
            offset = image.offset(section['va'], section['size'])
        except ValueError:
            continue
        blob = image.data[offset:offset + section['size']]
        for variant in variants:
            needle = variant.encode('latin-1') + b'\0'
            start = 0
            while True:
                position = blob.find(needle, start)
                if position < 0:
                    break
                address = section['va'] + position
                candidate = image.cstring(address)
                if candidate is not None and candidate.rstrip('\r\n') == stripped:
                    result.add(address)
                start = position + 1
    return result


def suffix_candidates(image: Image, text: str) -> set[int]:
    if '/' not in text:
        return set()
    parts = text.split('/')
    if len(parts) < 2:
        return set()
    tail = '/'.join(parts[-2:])
    needle = b'/' + tail.encode('latin-1') + b'\0'
    result: set[int] = set()
    for section in _cstring_sections(image):
        try:
            offset = image.offset(section['va'], section['size'])
        except ValueError:
            continue
        blob = image.data[offset:offset + section['size']]
        start = 0
        while True:
            position = blob.find(needle, start)
            if position < 0:
                break
            string_start = blob.rfind(b'\0', 0, position + 1) + 1
            address = section['va'] + string_start
            candidate = image.cstring(address)
            if candidate is not None and candidate.endswith('/' + tail):
                result.add(address)
            start = position + 1
    return result


def build_ref_votes(original: Side, native: Side, pairs: dict[int, int]) -> dict[int, Counter]:
    votes: dict[int, Counter] = defaultdict(Counter)
    for orig, native_address in pairs.items():
        left = original.functions.get(orig)
        right = native.functions.get(native_address)
        if not left or not right:
            continue
        by_offset: dict[int, list[int]] = defaultdict(list)
        for offset, address in right.get('refs', ()):
            by_offset[offset].append(address)
        for offset, target in left.get('refs', ()):
            for address in by_offset.get(offset, ()):
                if native.in_mapped(address):
                    votes[target][address] += 1
    return votes


def resolve_pin_data(
    orig: int,
    record: dict,
    original: Side,
    native: Side,
    names: dict[str, set[int]],
    ref_votes: dict[int, Counter],
    content: set[int] | None = None,
    suffixes: set[int] | None = None,
) -> tuple[int, str]:
    content = set(content or ())
    suffixes = set(suffixes or ())
    text = original.image.cstring(orig)
    pin_section = (record.get('sections') or [None, None])[1]

    def valid(address: int) -> bool:
        if not native.in_mapped(address):
            return False
        if text is not None:
            return address in content or address in suffixes
        return _same_section(native, address, pin_section)

    raw_votes = Counter(ref_votes.get(orig, {}))
    filtered = Counter({address: count for address, count in raw_votes.items() if valid(address)})
    if len(filtered) == 1:
        return next(iter(filtered)), 'refs'
    if filtered:
        ranked = filtered.most_common()
        if ranked[0][1] >= 2 and (len(ranked) == 1 or ranked[0][1] > ranked[1][1]):
            return ranked[0][0], 'refs-majority'
        symbol_addresses = names.get(record.get('name'), set())
        if len(symbol_addresses) == 1:
            base = next(iter(symbol_addresses))
            near = [address for address, _ in ranked if base <= address <= base + 0x100]
            if len(near) == 1:
                return near[0], 'refs-near-symbol'

    if text is not None:
        if len(content) == 1:
            return next(iter(content)), 'content'
        if len(suffixes) == 1:
            return next(iter(suffixes)), 'content-suffix'
        raise ValueError('no unique current string evidence')

    symbol_addresses = names.get(record.get('name'), set())
    if len(symbol_addresses) == 1:
        candidate = next(iter(symbol_addresses))
        if native.in_mapped(candidate) and _same_section(native, candidate, pin_section):
            return candidate, 'symbol'
    raise ValueError('no unique current data evidence')


def _data_record(
    record: dict,
    orig: int,
    candidate: int,
    method: str,
    original: Side,
    native: Side,
) -> dict:
    result = dict(record)
    result['native'] = hex(candidate)
    result['name'] = native.name_at(candidate)[0]
    result['sections'] = [original.section_of(orig), native.section_of(candidate)]
    if method.startswith('refs'):
        result['how'] = 'restored-refs'
    elif method.startswith('content'):
        result['how'] = 'restored-content'
    else:
        result['how'] = 'restored-symbol'
    result['repaired_by'] = method
    return result


def merge_maps(
    pin: dict,
    fresh: dict,
    original: Side,
    native: Side,
    content_by_orig: dict[int, set[int]] | None = None,
    suffix_by_orig: dict[int, set[int]] | None = None,
) -> tuple[dict, list[tuple[str, str]]]:
    content_by_orig = content_by_orig or {}
    suffix_by_orig = suffix_by_orig or {}
    names = _name_index(native)
    original_starts = set(original.starts)
    native_starts = set(native.starts)
    functions: dict[str, dict] = {}
    unresolved: list[tuple[str, str]] = []

    for key, record in fresh.get('functions', {}).items():
        orig, target = int(key, 16), int(record['native'], 16)
        if orig not in original.functions and orig not in original_starts:
            raise ValueError(f'fresh function key is not an original start: {key}')
        if target not in native_starts or not native.in_exec(target):
            raise ValueError(f'fresh function target is not a native start: {key} -> {target:#x}')
        functions[key] = dict(record)

    for key, record in pin.get('functions', {}).items():
        if key in functions:
            continue
        orig = int(key, 16)
        if orig not in original.functions and orig not in original_starts:
            unresolved.append((key, 'pin-only function key is not an original start'))
            continue
        try:
            candidate, method = resolve_pin_function(orig, record, original, native, names)
        except ValueError as error:
            unresolved.append((key, str(error)))
            continue
        updated = dict(record)
        updated['native'] = hex(candidate)
        found_name, found_addend = native.name_at(candidate)
        if found_name is not None:
            updated['name'] = found_name
            updated['addend'] = found_addend
        updated['repaired_by'] = method
        functions[key] = updated

    pairs = {int(key, 16): int(record['native'], 16) for key, record in functions.items()}
    ref_votes = build_ref_votes(original, native, pairs)
    data: dict[str, dict] = {}

    for key, record in fresh.get('data', {}).items():
        orig, target = int(key, 16), int(record['native'], 16)
        if not original.in_mapped(orig) or not native.in_mapped(target):
            raise ValueError(f'fresh data target is not mapped: {key} -> {target:#x}')
        data[key] = dict(record)

    for key, record in pin.get('data', {}).items():
        if key in data:
            continue
        orig = int(key, 16)
        if not original.in_mapped(orig):
            unresolved.append((key, 'pin-only data key is not mapped'))
            continue
        try:
            candidate, method = resolve_pin_data(
                orig, record, original, native, names, ref_votes,
                content_by_orig.get(orig), suffix_by_orig.get(orig),
            )
        except ValueError as error:
            unresolved.append((key, str(error)))
            continue
        data[key] = _data_record(record, orig, candidate, method, original, native)

    payload = dict(pin)
    payload['functions'] = functions
    payload['data'] = data
    payload['matcher_version'] = fresh.get('matcher_version')
    payload['matcher_signature'] = fresh.get('matcher_signature')
    if 'method' in fresh:
        payload['method'] = fresh['method']
    payload['conflicts'] = fresh.get('conflicts', [])
    stats = dict(fresh.get('stats', {}))
    stats['functions_matched'] = len(functions)
    stats['data_matched'] = len(data)
    stats['functions_by_method'] = dict(Counter(record.get('how') for record in functions.values()))
    stats['data_by_method'] = dict(Counter(record.get('how') for record in data.values()))
    payload['stats'] = stats
    if 'reference_sha256' in fresh:
        payload['reference_sha256'] = fresh['reference_sha256']
    return payload, unresolved


def collect_auth_got_targets(cache: Image) -> list[tuple[int, int]]:
    ranges: list[tuple[int, int]] = []
    for _, (_, offset) in cache.entries.items():
        entry = Image(cache.data, offset)
        for section in entry.sections:
            if section.get('name') == '__auth_got' and section.get('size', 0):
                ranges.append((section['va'], section['va'] + section['size']))
    ranges.sort()
    merged: list[tuple[int, int]] = []
    for start, end in ranges:
        if merged and start <= merged[-1][1]:
            merged[-1] = (merged[-1][0], max(merged[-1][1], end))
        else:
            merged.append((start, end))
    starts = [start for start, _ in merged]
    result: list[tuple[int, int]] = []
    for site, fixup in cache.fixups().items():
        index = bisect_right(starts, site) - 1
        if index >= 0 and site < merged[index][1]:
            result.append((site, fixup[0]))
    return result


def verify_map(
    payload: dict,
    original: Side,
    native: Side,
    auth_got_targets: list[tuple[int, int]] | None = None,
) -> dict[str, int]:
    functions = {int(key, 16): int(record['native'], 16)
                 for key, record in payload.get('functions', {}).items()}
    data = {int(key, 16): int(record['native'], 16)
            for key, record in payload.get('data', {}).items()}
    original_starts = set(original.starts)
    native_starts = set(native.starts)
    bad: list[str] = []
    for orig, target in functions.items():
        if orig not in original.functions and orig not in original_starts:
            bad.append(f'function key {orig:#x} is not an original start')
        if target not in native_starts or not native.in_exec(target):
            bad.append(f'function {orig:#x} -> {target:#x} is not a native start')
    for orig, target in data.items():
        if not original.in_mapped(orig):
            bad.append(f'data key {orig:#x} is not mapped in the original')
        if not native.in_mapped(target):
            bad.append(f'data {orig:#x} -> {target:#x} is not mapped in the native')

    report = {
        'functions': len(functions),
        'data': len(data),
        'auth_got_slots': 0,
        'auth_got_kernel_targets': 0,
        'auth_got_function_targets': 0,
        'auth_got_data_targets': 0,
        'auth_got_unmapped_kernel_targets': 0,
        'auth_got_bad': 0,
    }
    if auth_got_targets:
        kernel_ranges = original.mapped

        def in_kernel(address: int) -> bool:
            return any(start <= address < end for start, end in kernel_ranges)

        report['auth_got_slots'] = len(auth_got_targets)
        for _, target in auth_got_targets:
            if not in_kernel(target):
                continue
            report['auth_got_kernel_targets'] += 1
            if target in functions:
                mapped = functions[target]
                if mapped in native_starts:
                    report['auth_got_function_targets'] += 1
                else:
                    report['auth_got_bad'] += 1
                    bad.append(f'auth_got function {target:#x} -> {mapped:#x} is not a start')
            elif target in data:
                mapped = data[target]
                if native.in_mapped(mapped):
                    report['auth_got_data_targets'] += 1
                else:
                    report['auth_got_bad'] += 1
                    bad.append(f'auth_got data {target:#x} -> {mapped:#x} is not mapped')
            else:
                report['auth_got_unmapped_kernel_targets'] += 1
    if bad:
        raise ValueError('pairing validation failed:\n  ' + '\n  '.join(bad[:30]))
    return report


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pin', type=Path, default=PIN_DIR / 'aligned-kernel.map.json')
    parser.add_argument('--fresh', type=Path, help='current matcher map; otherwise run fileset_match')
    parser.add_argument('--native', type=Path, default=DEFAULT_NATIVE)
    parser.add_argument('--kernelcache', type=Path, default=DEFAULT_KC)
    parser.add_argument('--reference', type=Path, default=DEFAULT_REFERENCE)
    parser.add_argument('--apply', action='store_true', help='write the repaired map back')
    args = parser.parse_args()

    for label, path in (('pin', args.pin), ('native', args.native),
                        ('kernelcache', args.kernelcache), ('reference', args.reference)):
        if not path.is_file():
            raise SystemExit(f'{label} input missing: {path}')

    raw = args.kernelcache.read_bytes()
    native_data = args.native.read_bytes()
    reference_data = args.reference.read_bytes()
    native_sha = sha256_bytes(native_data)
    kc_sha = sha256_bytes(raw)
    reference_sha = sha256_bytes(reference_data)
    pin = json.loads(args.pin.read_text())
    if args.fresh:
        fresh = json.loads(args.fresh.read_text())
    else:
        fresh = match_images(raw, native_data, reference_data=reference_data)

    expected_inputs = {
        'kernelcache_sha256': kc_sha,
        'native_sha256': native_sha,
        'entry': 'com.apple.kernel',
    }
    if fresh.get('inputs') != expected_inputs:
        raise SystemExit('fresh map inputs do not match current native/kernelcache')
    if fresh.get('matcher_version') != MATCHER_VERSION or \
            fresh.get('matcher_signature') != matcher_signature():
        raise SystemExit('fresh map predates the current fileset matcher')
    if fresh.get('reference_sha256') != reference_sha:
        raise SystemExit('fresh map reference does not match the current reference kernel')

    cache = Image(raw)
    entry_name = expected_inputs['entry']
    if entry_name not in cache.entries:
        raise SystemExit(f'missing fileset entry: {entry_name}')
    _, entry_offset = cache.entries[entry_name]
    entry = Image(raw, entry_offset)
    original = Side(entry, cache.fixups(), entry.mapped())
    native_image = Image(native_data)
    native = Side(native_image, native_image.fixups(), native_image.mapped())

    content_by_orig: dict[int, set[int]] = {}
    suffix_by_orig: dict[int, set[int]] = {}
    content_cache: dict[str, set[int]] = {}
    suffix_cache: dict[str, set[int]] = {}
    for key, record in pin.get('data', {}).items():
        if key in fresh.get('data', {}):
            continue
        orig = int(key, 16)
        text = original.image.cstring(orig)
        if text is None:
            continue
        if text not in content_cache:
            content_cache[text] = content_candidates(native.image, text)
        if text not in suffix_cache:
            suffix_cache[text] = suffix_candidates(native.image, text)
        content_by_orig[orig] = content_cache[text]
        suffix_by_orig[orig] = suffix_cache[text]

    payload, unresolved = merge_maps(
        pin, fresh, original, native, content_by_orig, suffix_by_orig,
    )
    print('pin', args.pin)
    print('pin_sha256', sha256(args.pin))
    print('native_sha256', native_sha, 'pin_native_sha256', pin.get('inputs', {}).get('native_sha256'))
    print('fresh_functions', len(fresh.get('functions', {})),
          'fresh_data', len(fresh.get('data', {})))
    print('merged_functions', len(payload.get('functions', {})),
          'merged_data', len(payload.get('data', {})))
    if unresolved:
        print('unresolved', len(unresolved))
        for key, reason in unresolved[:30]:
            print(' ', key, reason)
        raise SystemExit('some pin-only entries could not be validated; refusing to write')

    auth_targets = collect_auth_got_targets(cache)
    report = verify_map(payload, original, native, auth_targets)
    print('validation', report)
    payload['inputs'] = expected_inputs
    payload['reference_sha256'] = reference_sha

    if not args.apply:
        print('dry-run: not writing')
        return 0

    stamp = pin.get('inputs', {}).get('native_sha256', 'unknown')[:12]
    backup = args.pin.parent / f'aligned-kernel.map.json.bak-{stamp}-stale'
    if not backup.exists():
        shutil.copy2(args.pin, backup)
        print('backup', backup)
    text = json.dumps(payload, indent=2) + '\n'
    for path in (args.pin, WORK_MAP, HELPER_MAP, DEVICE_ART, PORT_ART):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        print('installed', path)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
