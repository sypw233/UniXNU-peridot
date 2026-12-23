#!/usr/bin/env python3
"""Trace D17AP kmod starts, constructors and early init through direct calls.

This is a static lower bound. Indirect dispatch and runtime decisions are unknown.
"""
from collections import deque
from hashlib import sha256
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
from fileset_emit import MASK64, prelink_info
from kc_image import Image, scan

PROVIDERS = {
    'com.apple.security.AppleImage4': '_img4_interface_register',
    'com.apple.security.Image4': '_image4_v2_interface_register',
    'com.apple.driver.AppleMobileFileIntegrity': '_amfi_interface_register',
}


def trace(cache, fixups, entry, extra, functions, unresolved):
    name = entry['CFBundleIdentifier']
    image = Image(cache.data, cache.entries[name][1])
    starts = sorted(image.function_starts())
    text = next(s for s in image.sections if s['name'] == '__text')
    end = text['va'] + text['size']
    starts = [s for s in starts if text['va'] <= s < end]
    bounds = dict(zip(starts, starts[1:] + [end]))
    # Packed 64-bit kmod_info.start and the D17AP compiler's module wrapper.
    wrapper = fixups[(entry['_PrelinkKmodInfo'] & MASK64) + 180][0]
    code = image.read(wrapper, 36)
    refs = scan(code, wrapper)[1]
    if len(refs) != 1 or code[12:16] != bytes.fromhex('100140f9'):
        raise ValueError(f'Unrecognized start wrapper in {name}')
    slot = refs[0][1]
    # AMFI leaves this optional callback null and uses early init instead.
    roots = [] if image.read(slot, 8) == bytes(8) else [fixups[slot][0]]
    if extra:
        roots.append(int(extra, 16))
    for section in image.sections:
        if section['name'] == '__mod_init_func':
            roots.extend(fixups[section['va'] + off][0] for off in range(0, section['size'], 8))
    if not set(roots) <= bounds.keys():
        raise ValueError(f'Unknown entry points in {name}')
    paths = {}
    queue = deque([[x] for x in roots])
    seen = set()
    while queue:
        path = queue.popleft()
        x = path[-1]
        if x in seen:
            continue
        seen.add(x)
        if x in bounds:
            calls = scan(image.read(x, bounds[x] - x), x)[0]
            queue.extend(path + [target] for _, target, _ in calls)
        elif (image.section(x) or {}).get('name') == '__auth_stubs':
            refs = scan(image.read(x, 16), x)[1]
            if len(refs) == 1 and refs[0][1] in fixups:
                target = fixups[refs[0][1]][0]
                paths.setdefault(hex(target), list(map(hex, path)))
    return {'roots': list(map(hex, roots)), 'imports': len(paths),
            'registration_paths': [v for t, v in paths.items() if functions.get(t, {}).get('name') == PROVIDERS.get(name, "")],
            'unresolved_paths': {t: v for t, v in paths.items() if t in unresolved}}


if __name__ == '__main__':
    report = ROOT / 'out/artifacts/driver-fileset/kernel/peridot-ios27-kernel.json'
    plan = json.loads(report.read_text())
    pairing = json.loads(report.with_suffix('.map.json').read_text())
    cache = Image((ROOT / 'out/ipsw/24A446/kernelcache.decompressed').read_bytes())
    if (sha256(cache.data).hexdigest() != pairing['inputs']['kernelcache_sha256'] or
            plan['inputs'] != pairing['inputs'] or int(plan['collection_slide'], 16)):
        raise ValueError('Expected matching unslid D17AP inputs')
    entries = {e['CFBundleIdentifier']: e for e in prelink_info(cache)[1]['_PrelinkInfoDictionary']}
    fixups = cache.fixups()
    results = {}
    for name in plan['closure']:
        if name not in cache.entries or name not in entries or '_PrelinkKmodInfo' not in entries[name]:
            continue
        result = trace(cache, fixups, entries[name], plan['early_security_init'].get(name),
                       pairing['functions'], plan['stubbed'].get(name, {}))
        results[name] = result
        if name not in PROVIDERS and not result['unresolved_paths']:
            continue
        print(name, result['imports'], 'imports,', len(result['unresolved_paths']), 'unresolved,',
              len(result['registration_paths']), 'registration paths')
    report.with_suffix('.startup.json').write_text(json.dumps(results, indent=2) + '\n')
