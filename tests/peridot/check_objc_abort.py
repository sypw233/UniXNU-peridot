"""Check a captured EL0 fault against the local, expanded D17AP SystemOS image."""
import argparse
from collections import Counter
import hashlib
import json
import mmap
from pathlib import Path
import struct
import sys

import cv2

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))
from peridot_grid import decode, indexed_record

SYSTEM_OS = ROOT / 'out/ipsw/24A446/043-70208-711.dmg'
SHA256 = '6e346deb530be9eab38825c1f48e218733333500363dc875f26c502b52beac30'
# Locations in this exact expanded APFS container, never device offsets.
MAIN, TEXT, DATA = 0x20d93000, 0x20e53000, 0x7efaf000


def capture(directory):
    entry = json.loads((directory / 'entry.json').read_bytes())
    if entry.get('user_record_version') != 2:
        raise ValueError('Expected an indexed record')
    votes = Counter(decode(cv2.imread(str(f)), tagged=True, compact=True, critical=True)
                    for f in directory.glob('grid*.jpg'))
    votes.pop(None, None)
    if votes[0xfffffff09020002c] < 3 or votes[0xfffffff07a69dda4] < 3:
        raise ValueError('Expected a stable init SIGSEGV display')
    record = indexed_record(votes)
    if not record or record[0] != 1 or record[-2:] != (0x92000004, 1):
        raise ValueError('Expected a complete EL0 data translation fault')
    return record[1:4]


def match(image, pc, far, lr):
    for header in (MAIN, TEXT, DATA):
        if image[header:header+16] != b'dyld_v1  arm64e\0':
            raise ValueError('Unexpected D17AP subcache')
    region, _, limit = struct.unpack_from('<3Q', image, MAIN + 0xe0)
    images, count = struct.unpack_from('<QQ', image, MAIN + 136)
    objc, size, name = struct.unpack_from('<Q2I', image, MAIN + images + 16)
    if not count or image[MAIN+name:image.find(b'\0', MAIN+name)] != b'/usr/lib/libobjc.A.dylib':
        raise ValueError('Unexpected first text image')
    base = struct.unpack_from('<Q', image, TEXT + struct.unpack_from('<I', image, TEXT + 16)[0])[0]
    table, n = struct.unpack_from('<2I', image, DATA + 0x138)
    for slide in range(0, min(pc - objc, limit) + 1, 4096):
        fault, ret = pc - slide, (lr & ((1 << 38) - 1)) - slide
        if not (objc <= fault < objc + size and objc <= ret < objc + size):
            continue
        # Match both the load through x19 and the caller's isa mask, then
        # resolve the direct BL target independently of the frame's PC.
        if struct.unpack_from('<4I', image, TEXT + fault - base - 12) != (
                0xaa0003f3, 0xb4005100, 0xaa0103fc, 0xf9400268):
            continue
        load, mask, _, _, call = struct.unpack_from('<5I', image, TEXT + ret - base - 20)
        if (load, mask) != (0xf9400268, 0x927d9d00) or call >> 26 != 0b100101:
            continue
        target = ret - 4 + (((call & 0x3ffffff) ^ 0x2000000) - 0x2000000) * 4
        if target + 0x30 != fault or far >> 43 or far < (1 << 38):
            continue
        # Static comparison only. No value is written to the kernel or cache.
        obj = (far & ((1 << 38) - 1)) - slide
        for i in range(n):
            va, length, off, info, info_size, flags = struct.unpack_from('<6Q', image, DATA + table + i*56)
            if not va <= obj < va + length or not info_size or not flags & 1:
                continue
            version, granule, _, _, add = struct.unpack_from('<4IQ', image, DATA + info)
            if (version, granule, add) != (5, 16384, region):
                continue
            raw, = struct.unpack_from('<Q', image, DATA + off + obj - va)
            if raw >> 63 and (raw & 0x3ffffffff) + add == obj:
                yield dict(slide=hex(slide), objc_pc=hex(fault), caller=hex(ret-4), metaclass=hex(obj))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    args = parser.parse_args()
    state = capture(args.directory)
    with SYSTEM_OS.open('rb') as file:
        if hashlib.file_digest(file, 'sha256').hexdigest() != SHA256:
            raise SystemExit('Unexpected SystemOS digest')
        with mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as image:
            matches = list(match(image, *state))
    if len(matches) != 1:
        raise SystemExit('No unique match for the 38-bit ObjC fault')
    print(json.dumps(matches[0], indent=2))
