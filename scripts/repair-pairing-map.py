#!/usr/bin/env python3
"""Re-resolve pinned pairing map native addresses by symbol name.

rebase-pairing-pin.py takes the native address of common keys from the
"fresh" matcher map.  But `unixnu.kernel` runs ensure-pairing-pin before
prelink, so the work map handed back as "fresh" is usually just the
installed pin: the merge copies every stale address onto itself and the
pin never notices that the native kernel has moved (for example after a
rebuild that changed code size).

On the peridot iOS 27.0.1 root-trust build this left 4882 of 9541 function
pairs pointing at addresses that are not even function starts in the
current native kernel (e.g. `_panic` -> `_panic_init + 0xb8`), so emitted
auth-stub GOT slots landed 0x20 before the real target and the kernel
panicked right after the boot menu.

This script re-resolves each entry from its recorded `name` (+ `addend`) in
the current native symbol table and validates the result.  Entries whose
name is ambiguous (duplicate local symbols) are kept only when their
current address is already a function start.

The repaired map is installed everywhere the prelink reads/writes it, and
the old pin is kept as aligned-kernel.map.json.bak-<old-native-sha12>-stale.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / 'kits' / 'XnuPrelink'))
from kc_image import Image  # noqa: E402
from fileset_match import Side  # noqa: E402

PIN_DIR = Path('/home/sypw/.cache/peridot27/helpers/pairing-pin')
WORK_MAP = Path('/home/sypw/.cache/peridot27/port/out/peridot/ios-27.0.1-24A446/peridot/kernel/kernel.map.json')
HELPER_MAP = Path('/home/sypw/.cache/peridot27/helpers/aligned-kernel.map.json')
DEFAULT_NATIVE = Path(
    '/home/sypw/.cache/peridot27/port/out/peridot/ios-27.0.1-24A446/peridot/tree/build/xnu/'
    'ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf'
)
NM = Path('/home/sypw/.cache/peridot27/host/usr/bin/llvm-nm-18')
DEFAULT_KC = Path('/home/sypw/.cache/peridot27/port/out/ipsw/24A446/kernelcache.decompressed')
DEVICE_ART = Path('/mnt/f/other_project/UniXNU-peridot/out/artifacts/driver-fileset/kernel/peridot-ios27-kernel.map.json')
PORT_ART = Path('/home/sypw/.cache/peridot27/port/out/artifacts/driver-fileset/kernel/peridot-ios27-kernel.map.json')

MASK = 0xFFFFFFF
FULL_BASE = 0xFFFFFFF000000000


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def load_symbols(native: Path) -> dict[str, list[int]]:
    out = subprocess.check_output([str(NM), '-n', str(native)], text=True, errors='replace')
    syms: dict[str, list[int]] = defaultdict(list)
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 3:
            continue
        try:
            addr = int(parts[0], 16)
        except ValueError:
            continue
        syms[parts[2]].append(addr & MASK)
    return syms


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pin', type=Path, default=PIN_DIR / 'aligned-kernel.map.json')
    parser.add_argument('--native', type=Path, default=DEFAULT_NATIVE)
    parser.add_argument('--kernelcache', type=Path, default=DEFAULT_KC)
    parser.add_argument('--apply', action='store_true', help='write the repaired map back')
    args = parser.parse_args()

    payload = json.loads(args.pin.read_text())
    native_sha = sha256(args.native)
    kc_sha = payload.get('inputs', {}).get('kernelcache_sha256')
    print('pin', args.pin)
    print('pin_sha256', sha256(args.pin))
    print('native_sha256', native_sha, 'pin_native_sha256', payload.get('inputs', {}).get('native_sha256'))
    if payload.get('inputs', {}).get('native_sha256') != native_sha:
        raise SystemExit('pin inputs.native_sha256 does not match current native; refuse to guess')

    data = args.native.read_bytes()
    image = Image(data, 0)
    starts = {addr & MASK for addr in image.function_starts()}
    syms = load_symbols(args.native)

    raw = args.kernelcache.read_bytes()
    cache = Image(raw)
    entry_name = payload.get('inputs', {}).get('entry', 'com.apple.kernel')
    _, entry_at = cache.entries[entry_name]
    entry = Image(raw, entry_at)
    original = Side(entry, cache.fixups(), entry.mapped())
    native_side = Side(image, image.fixups(), image.mapped())
    native_fn = {(a & MASK): fn for a, fn in native_side.functions.items()}

    funcs = payload['functions']
    fixed = already = ambiguous = disambiguated = bad = 0
    changed_examples = []
    for key, entry in funcs.items():
        cur = int(entry['native'], 16) & MASK
        name = entry.get('name')
        addend = int(entry.get('addend') or 0)
        candidates = syms.get(name, [])
        new = None
        if len(candidates) == 1:
            target = (candidates[0] + addend) & MASK
            if target in starts:
                new = target
        if new is None:
            ambiguous += 1
            valid = [((c + addend) & MASK) for c in candidates]
            valid = [v for v in valid if v in starts]
            orig_fn = original.functions.get(int(key, 16))
            if len(valid) > 1 and orig_fn:
                same_digest = [v for v in valid
                               if native_fn.get(v, {}).get('digest') == orig_fn.get('digest')]
                if same_digest:
                    valid = same_digest
            if len(valid) > 1 and orig_fn:
                size = orig_fn['end'] - int(key, 16)
                sized = [v for v in valid
                         if abs((native_fn[v]['end'] - (FULL_BASE | v)) - size) <= 4]
                if sized:
                    valid = sized
            if valid:
                # Every stale address observed on this rebuild moved forward by
                # 0x18 or 0x20; identical clones (same digest) keep that delta.
                valid.sort(key=lambda v: (0 if v - cur in (32, 24) else 1, abs(v - cur)))
                new = valid[0]
                disambiguated += 1
                if new != cur:
                    fixed += 1
                    if len(changed_examples) < 10:
                        changed_examples.append((key, name, hex(cur), hex(new)))
                    entry['native'] = hex(FULL_BASE | new)
                else:
                    already += 1
                print('DISAMBIGUATE', key, name, 'cur', hex(cur), '->', hex(new),
                      'candidates', [hex(v) for v in valid])
                continue
        if new is None:
            if cur in starts:
                already += 1
            else:
                bad += 1
                print('UNRESOLVED', key, entry, 'cur_in_starts', cur in starts,
                      'candidates', [hex(c) for c in candidates])
            continue
        if new == cur:
            already += 1
        else:
            fixed += 1
            if len(changed_examples) < 10:
                changed_examples.append((key, name, hex(cur), hex(new)))
            entry['native'] = hex(FULL_BASE | new)

    print('functions', len(funcs), 'already_ok', already, 'fixed', fixed,
          'ambiguous_disambiguated', disambiguated, 'ambiguous_kept', ambiguous - disambiguated,
          'unresolved_not_start', bad)
    for key, name, old, new in changed_examples:
        print('  fix', key, name, old, '->', new)

    if bad:
        raise SystemExit('some entries could not be resolved to a function start; aborting')

    payload['inputs'] = {
        'kernelcache_sha256': kc_sha,
        'native_sha256': native_sha,
        'entry': payload.get('inputs', {}).get('entry', 'com.apple.kernel'),
    }
    if not args.apply:
        print('dry-run: not writing')
        return 0

    stamp = payload['inputs']['native_sha256'][:12]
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