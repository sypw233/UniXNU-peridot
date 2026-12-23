"""Map the camera's panic return PCs to UFS probe labels for one fileset."""
import argparse
import hashlib
import json
from pathlib import Path
import sys

from capstone import Cs, CS_ARCH_ARM64

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'kits/XnuPrelink'))
from fileset_match import Image


def sites(native, collection, slide):
    symbols = native.symbols()
    panic = next(pc for pc, names in symbols.items() if '_panic' in names) + slide
    for name in ('__ZN9NativeUfs5startEP9IOService', '__ZL17mediaReportThreadPvi', '_sheng_pmgr_run'):
        start = next((pc for pc, names in symbols.items() if name in names), None)
        if start is not None:
            yield from function_sites(collection, symbols, start, slide, panic)


def function_sites(collection, symbols, start, slide, panic):
    size = min(pc for pc in symbols if pc > start) - start
    decoder = Cs(CS_ARCH_ARM64, 0)
    decoder.detail = True
    address = None
    for ins in decoder.disasm(collection.read(start + slide, size), start + slide):
        if ins.mnemonic == 'adrp' and ins.op_str.startswith('x0,'):
            address = ins.operands[1].imm & ((1 << 64) - 1)
        elif address and ins.mnemonic == 'add' and ins.op_str.startswith('x0, x0, #'):
            address += ins.operands[2].imm
        elif ins.mnemonic == 'bl':
            if address and (ins.operands[0].imm & ((1 << 64) - 1)) == panic:
                text = collection.read(address, 96).split(b'\0')[0].split(b' @%s')[0]
                if text.startswith((b'PERIDOT_', b'NATIVE_UFS media report')):
                    yield ins.address + 4, text.decode('ascii')
            address = None
        elif ins.mnemonic.startswith('b.') or ins.mnemonic in ('b', 'ret', 'blr'):
            address = None


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('native', type=Path)
    parser.add_argument('kernel', type=Path)
    parser.add_argument('--capture', type=Path, help='decode a matching capture directory')
    args = parser.parse_args()
    layout = json.loads(args.kernel.with_suffix('.json').read_text())['statistics']['segment_layout']['__TEXT_EXEC']
    data = args.kernel.read_bytes()
    labels = dict(sites(Image(args.native.read_bytes()), Image(data), int(layout['new'], 0) - int(layout['old'], 0)))
    if 'PERIDOT_APFS_PAIR_OK' not in labels.values():
        sys.exit('No APFS marker found. Check the native symbols and fileset layout.')
    digest = hashlib.sha256(data).hexdigest()
    print(digest)
    if args.capture:
        import cv2
        from peridot_grid import last_stable
        entry = json.loads((args.capture / 'entry.json').read_bytes())
        if entry.get('source_sha256') != digest or entry.get('ufs_probe') not in (0, 11, 12):
            sys.exit('Capture does not match this kernel or probe')
        frames = sorted((p for p in args.capture.glob('grid*.jpg') if p.stem[4:].isdigit()),
                        key=lambda path: int(path.stem[4:]))
        result = last_stable(cv2.imread(str(path)) for path in frames)
        if not result:
            sys.exit('No stable grid')
        pc, count = result
        print(hex(pc), count, 'frames', labels.get(pc, 'outside the UFS diagnostic labels'))
    else:
        for pc, label in sorted(labels.items()):
            print(hex(pc), label)
