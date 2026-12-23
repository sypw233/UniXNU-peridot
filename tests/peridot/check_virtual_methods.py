"""Cross-check pinned D17AP functions, data and virtual methods against the linked map."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import sys
from types import SimpleNamespace

PRELINK = Path(__file__).resolve().parents[2] / 'kits/XnuPrelink'
sys.path.insert(0, str(PRELINK))
from fileset_match import Image, vtable_slots


def side(image, fixups):
    ranges = [range(seg['va'], seg['va'] + seg['size']) for seg in image.segments
              if seg['name'] == '__TEXT_EXEC']
    return SimpleNamespace(fixups=fixups, in_exec=lambda addr: any(addr in r for r in ranges))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('kernelcache', 'native', 'link_map'):
        parser.add_argument(key, type=Path)
    args = parser.parse_args()
    fixture = json.loads((PRELINK / 'fixtures/fileset-d17ap-24A446-symbols.json').read_bytes())
    raw = args.kernelcache.read_bytes()
    if hashlib.sha256(raw).hexdigest() != fixture['inputs']['kernelcache_sha256']:
        raise ValueError('Unexpected kernelcache')
    kc = Image(raw)
    kernel = Image(raw, kc.entries['com.apple.kernel'][1])
    native = Image(args.native.read_bytes())
    original = side(kernel, kc.fixups())
    built = side(native, native.fixups())
    symbols = native.symbols()
    linked = json.loads(args.link_map.read_bytes())
    if hashlib.sha256(native.data).hexdigest() != linked['inputs']['native_sha256']:
        raise ValueError('Native symbols do not belong to the linked kernel')
    # Check the original ABI independently of the fixture used by the linker.
    for table, addr, expected in [
        ('functions', '0xfffffff00a25f990', '_thread_policy_set'),
        ('functions', '0xfffffff00a3ff728', '_VNOP_IOCTL'),
        ('functions', '0xfffffff00a401318', '_VNOP_GETXATTR'),
        ('functions', '0xfffffff00aa0be94', '_mac_vnop_removexattr'),
        # The first import takes a proc and returns a retained persona.
        # Only the second takes a persona and consumes the reference.
        ('functions', '0xfffffff00a6fe82c', '_proc_persona_get'),
        ('functions', '0xfffffff00a6fe948', '_persona_put'),
        ('functions', '0xfffffff00a6ff5c4', '_current_persona_get'),
        ('functions', '0xfffffff00a6ffea4', '_persona_get_type'),
        ('functions', '0xfffffff00a6fff50', '_persona_get_uid'),
        ('functions', '0xfffffff00a8df040', '_IORecursiveLockAlloc'),
        ('functions', '0xfffffff00a8df120', '_IORecursiveLockLock'),
        ('functions', '0xfffffff00a8df1ec', '_IORecursiveLockUnlock'),
        ('functions', '0xfffffff00a8df228', '_IORecursiveLockHaveLock'),
        ('data', '0xfffffff00ad750e0', '_rootvp'),
        ('data', '0xfffffff00ad7507c', '_rootdev'),
        ('data', '0xfffffff00acf8df0', '_vnop_getxattr_desc'),
    ]:
        row = linked[table].get(addr)
        if not row or row.get('addend', 0) or expected not in symbols.get(int(row['native'], 16), ()):
            raise ValueError(f'Incorrect D17AP ABI at {addr}, expected {expected}')
    locks = {'_IOSimpleLockAlloc', '_IOSimpleLockFree', '_lck_spin_lock', '_lck_spin_unlock'}
    seen = set()
    for record in fixture['functions']:
        name = record['native_symbol']
        address = record['original']
        if address in seen:
            raise ValueError(f'Duplicate original function at {address}')
        seen.add(address)
        code = kernel.read(int(address, 16), record['original_size'])
        binding = linked['functions'].get(address)
        if (hashlib.sha256(code).hexdigest() != record['original_sha256'] or not binding
                or binding['addend'] or name not in symbols.get(int(binding['native'], 16), ())):
            raise ValueError(f'{name}: missing or incorrect reviewed binding at {address}')
        locks.discard(name)
    # A reference-order match confused wake-one with wake-all on 24A446.
    for pc, name, one in ((0xfffffff00a71bfdc, '_wakeup', 0),
                          (0xfffffff00a71bfec, '_wakeup_one', 1)):
        entry = linked['functions'][hex(pc)]
        flag = int.from_bytes(kernel.read(pc + 4, 4), 'little')
        if flag != (0x52800001 | (one << 5)) or entry['name'] != name or entry['how'] != 'reviewed':
            raise ValueError(f'{name}: incorrect thread_wakeup_prim wake-one flag or binding')
    # Both matching wrappers inline the notification lock. Only the second
    # passes kIONotifyOnce to copyExistingServices and returns one IOService.
    for pc, method, once in ((0xfffffff00a90e5ec, 'getMatchingServices', 0),
                             (0xfffffff00a90e6c8, 'copyMatchingService', 1)):
        entry = linked['functions'][hex(pc)]
        name = f'__ZN9IOService19{method}EP12OSDictionary'
        if (kernel.read(pc + 92, 8) != bytes.fromhex('81008052') + (0x52800002 | (once << 5)).to_bytes(4, 'little')
                or name not in symbols[int(entry['native'], 16)] or entry['addend']):
            raise ValueError(f'{method}: wrong matching state, notification flags or binding')
    mutex = linked['functions']['0xfffffff00a206000']
    if '_lck_mtx_lock' not in symbols[int(mutex['native'], 16)] or mutex['addend']:
        raise ValueError('The ApplePMGR mutex import was displaced')
    if locks:
        raise ValueError(f'Missing storage lock identities: {sorted(locks)}')
    print(f'PASS: {len(seen)} reviewed bindings including four storage lock functions')
    data_seen = set()
    for record in fixture['data']:
        address = record['original']
        name = record['native_symbol']
        binding = linked['data'].get(address)
        if not binding or address in data_seen:
            raise ValueError(f'{name}: missing or duplicate data at {address}')
        base = int(binding['native'], 16) - record.get('addend', 0)
        if name not in symbols.get(base, ()):
            raise ValueError(f'{name}: incorrect native data at {address}')
        data_seen.add(address)
    print(f'PASS: {len(data_seen)} reviewed data bindings')
    checked = 0
    tables = set()
    for record in fixture['functions']:
        match = re.match(r'(__ZTV\w+) at (0x\w+), vtable offset (0x\w+), discriminator (0x\w+)\.', record['evidence'])
        if not match:
            continue
        name, address, offset, tag = match.groups()
        base = int(address, 16)
        dest = int(linked['data'][address]['native'], 16)
        left = vtable_slots(original, base)
        right = vtable_slots(built, dest)
        if name not in symbols[dest] or [p[1:] for p in left] != [p[1:] for p in right]:
            raise ValueError(f'{name}: incompatible virtual table')
        slot, remainder = divmod(int(offset, 16) - 16, 8)
        if remainder or not 0 <= slot < len(left):
            raise ValueError(f'{name}: invalid slot {offset}')
        addr = record['original']
        target = right[slot][0]
        if (left[slot][0] != int(addr, 16) or left[slot][3] != int(tag, 16)
                or record['native_symbol'] not in symbols[target]
                or int(linked['functions'][addr]['native'], 16) != target):
            raise ValueError(f'{name}: wrong binding at {offset}')
        checked += 1
        tables.add(name)
    if checked < 94:
        raise ValueError(f'Expected at least 94 checked methods, got {checked}')
    print(f'PASS: {checked} linked methods in {len(tables)} virtual tables')


if __name__ == '__main__':
    main()
