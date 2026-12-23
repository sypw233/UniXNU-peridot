"""Group remaining APFS and IOStorageFamily imports for offline review. Never writes bindings."""
import argparse
import csv
import json
from bisect import bisect_left, bisect_right
from pathlib import Path
import sys
from collections import defaultdict

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
from fileset_match import Image, scan

CLIENTS = {'com.apple.filesystems.apfs', 'com.apple.iokit.IOStorageFamily'}


def bodies(image, starts):
    # Ignore only a leading ARM64 BTI c. Do not mask offsets, registers or branches.
    for start, end in zip(starts, starts[1:]):
        if end - start <= 512:
            yield start, image.read(start, end - start).removeprefix(bytes.fromhex('5f2403d5'))


def index(image):
    names = image.symbols()
    result = defaultdict(set)
    for start, body in bodies(image, sorted(image.function_starts())):
        if body:
            result[body].update(names.get(start, ()))
    return result


def storage_sites(raw, original, return_pc=None, adjacent=False):
    """Index B/BL to 16-byte authenticated import stubs, excluding indirect dispatch."""
    fixups = original.fixups()
    sites = defaultdict(list)
    for client in sorted(CLIENTS):
        image = Image(raw, original.entries[client][1])
        sections = {s['name']: s for s in image.sections if s['segment'] == '__TEXT_EXEC'}
        stubs = sections['__auth_stubs']
        targets = {}
        for pc in range(stubs['va'], stubs['va'] + stubs['size'] - 15, 16):
            refs = scan(image.read(pc, 16), pc)[1]
            slots = {slot for _, slot, _ in refs if slot in fixups}
            if len(slots) == 1:
                targets[pc] = fixups[slots.pop()][0]
        text = sections['__text']
        branches = scan(image.read(text['va'], text['size']), text['va'])[0]
        if return_pc is not None:
            call = return_pc - 4
            if not any(pc == call and bl and dest in targets for pc, dest, bl in branches):
                continue
            starts = sorted(x for x in image.function_starts() if text['va'] <= x < text['va'] + text['size'])
            starts.append(text['va'] + text['size'])
            idx = bisect_right(starts, call)
            if not idx or idx == len(starts):
                raise ValueError('Cannot bound the calling function')
            lo, hi = starts[idx-1:idx+1]
            print(f'{client} {lo:#x}..{hi:#x}', file=sys.stderr)
            selected = {lo}
            if adjacent:
                entries = set(starts[:-1])
                for pc, dest, _ in branches:
                    if lo <= pc < hi and dest in entries:
                        selected.add(dest)
                    if dest == lo and pc >= starts[0]:
                        selected.add(starts[bisect_right(starts, pc)-1])
            branches = [b for b in branches if b[0] >= starts[0]
                        and starts[bisect_right(starts, b[0])-1] in selected]
        for pc, dest, _ in branches:
            if dest in targets:
                sites[targets[dest]].append(hex(pc))
    if return_pc is not None and not sites:
        raise ValueError('No direct storage import call at return PC minus four')
    return sites


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dir', type=Path, default=ROOT / 'out/artifacts/driver-fileset/kernel')
    parser.add_argument('--reference', type=Path, default=ROOT / 'out/artifacts/driver-fileset/reference/release-reference.macho')
    parser.add_argument('--native', type=Path, default=ROOT / 'out/current-native.macho')
    parser.add_argument('--all-clients', action='store_true')
    parser.add_argument('--return-pc', type=lambda value: int(value, 0),
                        help='only list unresolved direct imports in the same storage function')
    parser.add_argument('--adjacent', action='store_true', help='include direct callers and callees within the same driver')
    args = parser.parse_args()
    if args.adjacent and args.return_pc is None:
        parser.error('--adjacent requires --return-pc')
    linked = json.loads((args.dir / 'peridot-ios27-kernel.map.json').read_bytes())
    with (args.dir / 'peridot-ios27-kernel.unresolved.csv').open(newline='') as source:
        records = list(csv.DictReader(source))
    ref = Image(args.reference.read_bytes())
    symbols = ref.symbols()
    addresses = {s: pc for pc, names in symbols.items() for s in names}
    raw = (ROOT / 'out/ipsw/24A446/kernelcache.decompressed').read_bytes()
    original = Image(raw)
    sites = storage_sites(raw, original, args.return_pc, args.adjacent)
    starts = sorted(Image(raw, original.entries['com.apple.kernel'][1]).function_starts())
    reference = sorted(ref.function_starts())
    sizes = {x: y - x for x, y in zip(starts, starts[1:])}
    code = dict(bodies(original, starts))
    ref_index = index(ref)
    native_index = index(Image(args.native.read_bytes()))
    anchors = sorted((int(key, 16), addresses[f['name']]) for key, f in linked['functions'].items()
                     if f['name'] in addresses and not f['addend'])
    keys = [pc for pc, _ in anchors]
    output = csv.writer(sys.stdout, lineterminator='\n')
    output.writerow(['target', 'clients', 'references', 'left', 'right', 'order_hint_only',
                     'original_bytes', 'order_hint_bytes', 'shared_body_names_only',
                     'reference_alias_count', 'native_alias_count', 'storage_branch_count', 'storage_branch_pcs'])
    for row in records:
        clients = row['all_consumers'].split(',')
        if not args.all_clients:
            clients = sorted(CLIENTS.intersection(clients))
        if row['kind'] != 'stubbed' or not clients:
            continue
        x = int(row['target'], 16)
        if args.return_pc is not None and x not in sites:
            continue
        i = bisect_left(keys, x)
        left = right = hint = hint_size = ''
        if 0 < i < len(anchors):
            a, b = anchors[i-1]
            u, v = anchors[i]
            left, right = symbols[b][0], symbols[v][0]
            lo, pos, hi = (bisect_left(starts, p) for p in (a, x, u))
            first, last = (bisect_left(reference, p) for p in (b, v))
            if (0 < hi - lo == last - first <= 64 and lo < pos < hi and hi < len(starts)
                    and last < len(reference) and (starts[lo], starts[pos], starts[hi]) == (a, x, u)
                    and (reference[first], reference[last]) == (b, v)):
                j = first + pos - lo
                hint = '|'.join(symbols.get(reference[j], ()))
                hint_size = reference[j+1] - reference[j]
        body = code.get(x)
        ref_names = ref_index.get(body, set())
        native_names = native_index.get(body, set())
        output.writerow([row['target'], '|'.join(clients), row['references'], left, right, hint,
                         sizes.get(x, ''), hint_size, '|'.join(sorted(ref_names & native_names)),
                         len(ref_names), len(native_names), len(sites[x]), '|'.join(sites[x])])


if __name__ == '__main__':
    main()
