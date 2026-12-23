"""Check D17AP PMGR registration records and inherited virtual slots offline."""
import hashlib
import json
from pathlib import Path
import sys
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[2]
PRELINK = ROOT / 'kits/XnuPrelink'
sys.path.insert(0, str(PRELINK))
from fileset_match import Image, scan, vtable_slots


def require(ok, message):
    if not ok:
        raise ValueError(message)


def main():
    raw = (ROOT / 'out/ipsw/24A446/kernelcache.decompressed').read_bytes()
    fixture = json.loads((PRELINK / 'fixtures/fileset-d17ap-24A446-symbols.json').read_bytes())
    require(hashlib.sha256(raw).hexdigest() == fixture['inputs']['kernelcache_sha256'], 'Expected 24A446')
    image = Image(raw)
    driver = Image(raw, image.entries['com.apple.driver.ApplePMGR'][1])
    starts = set(driver.function_starts())
    fixups = image.fixups()
    linked = json.loads((ROOT / 'out/artifacts/driver-fileset/kernel/peridot-ios27-kernel.map.json').read_bytes())
    native = Image((ROOT / 'out/current-native.macho').read_bytes())
    symbols = native.symbols()

    def side(im, pointers):
        text = next(s for s in im.segments if s['name'] == '__TEXT_EXEC')
        return SimpleNamespace(fixups=pointers, in_exec=lambda x: text['va'] <= x < text['va'] + text['size'])

    old, new = side(image, fixups), side(native, native.fixups())
    tables, metas = {}, {}
    for name, address, count in [('IOPMGR', 0xfffffff007c24900, 177), ('IOService', 0xfffffff007c60fb8, 168)]:
        key = f'{len(name)}{name}'
        dest = int(linked['data'][hex(address)]['native'], 16)
        require('__ZTV' + key in symbols[dest], name + ' native table')
        tables[name] = [s[1:] for s in vtable_slots(old, address)]
        require(len(tables[name]) == count and tables[name] == [s[1:] for s in vtable_slots(new, dest)], name + ' layout')
        meta = '__ZN' + key + '10gMetaClassE'
        # Resolve slot 7 of this particular table. Multiple inferred tables can share a name.
        getter = vtable_slots(old, address)[7][0]
        (_, metas[name], kind), = scan(image.read(getter, 16), getter)[1]
        entry = linked['data'][hex(metas[name])]
        require(kind == 'add' and entry['name'] == meta and meta in symbols[int(entry['native'], 16)], meta)

    for name, parent, registration, size, base, count in [
        ('ApplePMGRBase', 'IOPMGR', 0xfffffff008f793d8, 0x88, 0xfffffff007e8f118, 301),
        ('ApplePMGR', 'ApplePMGRBase', 0xfffffff008f68f88, 0x738d8, 0xfffffff007e85af8, 439),
        ('ApplePMGRNub', 'IOService', 0xfffffff008f7e290, 0x740, 0xfffffff007e8fc58, 168),
    ]:
        # x0 = metaclass, x1 = name, x2 = parent (local or imported), w3 = sizeof.
        length = 36 if size > 65535 else 32
        calls, refs, words = scan(driver.read(registration, length), registration)
        require(calls == [(registration + length - 4, 0xfffffff008f8c6ac, True)], name + ' constructor')
        require([w & 31 for w in words[:6]] == [0, 0, 1, 1, 2, 2], name + ' registers')
        (_, meta, _), (_, string, _), (_, ptr, kind) = refs
        require(driver.read(string, len(name)+1) == name.encode() + b'\0', name + ' class name')
        require((fixups[ptr][0] if kind == 'ldst' else ptr) == metas[parent], name + ' superclass')
        expected = [0x52800003 | ((size & 65535) << 5)]
        if size > 65535:
            expected.append(0x72a00003 | ((size >> 16) << 5))
        require(list(words[6:-1]) == expected, name + ' size')
        slots = vtable_slots(old, base)
        require(image.read(base, 16) == bytes(16) and len(slots) == count, name + ' vtable extent')
        getter = slots[7][0]
        code = driver.read(getter, 16)
        require(getter in starts and code[:4] == bytes.fromhex('5f2403d5') and code[-4:] == bytes.fromhex('c0035fd6')
                and scan(code, getter)[1] == [(getter+8, meta, 'add')], name + ' getMetaClass')
        metas[name] = meta
        tables[name] = [s[1:] for s in slots]
        require(tables[name][:len(tables[parent])] == tables[parent], name + ' inherited layout')
        print(f'PASS: {name} extends {parent}, size {size:#x}, {count} virtual slots')

    named = {name: addr for addr, names in symbols.items() for name in names}
    if '__ZTV12PeridotPower' not in named:
        return
    path = ROOT / 'out/artifacts/driver-fileset/kernel/peridot-ios27-kernel.macho'
    result = Image(path.read_bytes())
    report = json.loads(path.with_suffix('.json').read_bytes())
    require(hashlib.sha256(result.data).hexdigest() == report['candidate_sha256'], 'fileset digest')
    require(report['collection_slide'] == '0x0', '24A446 kext addresses')
    layout = report['statistics']['segment_layout']

    def relocated(addr):
        segment, = [s for s in layout.values() if 0 <= addr-int(s['old'], 16) < int(s['size'], 16)]
        return addr + int(segment['new'], 16) - int(segment['old'], 16)

    for name, target in [('__ZN9ApplePMGRC2EPK11OSMetaClass', 0xfffffff008f2867c),
                         ('__ZN9ApplePMGRD2Ev', 0xfffffff008f2884c),
                         ('_peridot_pmgr_nub_create', 0xfffffff008f7a928)]:
        pc = relocated(named[name])
        require(scan(result.read(pc, 8), pc)[0] == [(pc+4, target, False)], name)
        require(target in starts and result.read(target, 16) == driver.read(target, 16), name + ' target')
    final = result.fixups()
    retained_ranges = [
        (segment['va'], segment['va'] + segment['filesize'])
        for bundle in report['closure']
        if bundle in image.entries
        for segment in Image(raw, image.entries[bundle][1]).segments
        if segment['filesize']
    ]
    analytics_symbol = '__ZN9IOService22CoreAnalyticsSendEventEyP8OSStringP12OSDictionaryPFiP15OSMetaClassBase5IORPCE'
    require(image.read(0xfffffff00700fef0, 8) == (0xedf64411b90d31ca).to_bytes(8, 'little'),
            'D17AP CoreAnalytics RPC message ID')
    for name, target, pmgr_import in [
        (analytics_symbol, 0xfffffff00a8cf9a8, 0xfffffff007e929c0),
        ('_IOLockUnlock', 0xfffffff00a206b38, 0xfffffff007e92a78),
        ('_vsnprintf', 0xfffffff00a749d98, 0xfffffff007e92b48),
    ]:
        require(fixups[pmgr_import][0] == target, f'Original ApplePMGR {name} import')
        require(pmgr_import in final, f'ApplePMGR {name} import retained')
        resolved = relocated(named[name])
        for site, original in fixups.items():
            if original[0] == target and any(start <= site < end for start, end in retained_ranges):
                require(final.get(site) == (resolved, *original[1:]), f'{name} import at {site:#x}')
    print('PASS: CoreAnalytics, IOLockUnlock and vsnprintf imports and authentication metadata')

    table = named['__ZTV12PeridotPower'] + 16
    native_slots = native.fixups()
    for i in range(439):
        source = table + 8*i
        actual = final[relocated(source)]
        require(actual[1:] == tables['ApplePMGR'][i], f'provider ABI slot {i}')
        if i in (266, 280, 281):
            require(actual == fixups[0xfffffff007e85b08 + 8*i], f'inherited slot {i}')
        else:
            require(actual[0] == relocated(native_slots[source][0]), f'board implementation slot {i}')
    print('PASS: PeridotPower 439 slots and three direct ApplePMGR imports')


if __name__ == '__main__':
    main()
