"""Inspect a packed, single-volume APFS Data seed created by peridot-data-seed.py."""
from pathlib import Path
import struct
import sys
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'drivers/DarwinBoot/Test'))
import packed_ramdisk


def check_block(block):
    a = b = 0
    modulus = 0xffffffff
    for word in struct.unpack_from('<1022I', block, 8):
        a += word
        b += a
    low = modulus - (a + b) % modulus
    high = modulus - (a + low) % modulus
    if struct.unpack_from('<II', block) != (low, high):
        raise ValueError('APFS superblock checksum mismatch')


def inspect_data(path):
    if path.stat().st_size > packed_ramdisk.MAX_INPUT:
        raise ValueError('Oversized Data payload')
    size, ranges = packed_ramdisk.regions(path.read_bytes())
    if size < packed_ramdisk.PAGE or size > packed_ramdisk.MAX_LOGICAL or not ranges or ranges[0][0]:
        raise ValueError('Expected a volatile Data seed with a nonzero first page')
    header = ranges[0][1][:4096]
    check_block(header)
    if struct.unpack_from('<4sIQ', header, 32) != (b'NXSB', 4096, size // 4096):
        raise ValueError('APFS container geometry mismatch')
    xid, = struct.unpack_from('<Q', header, 16)
    volume, *others = struct.unpack_from('<100Q', header, 184)
    if not volume or any(others):
        raise ValueError('Expected a single APFS volume')
    # The Linux writer unmounts with a fresh volume superblock in the final transaction.
    ids = []
    for _, data in ranges:
        for at in range(0, len(data), 4096):
            page = data[at:at+4096]
            if page[32:36] == b'APSB' and struct.unpack_from('<QQ', page, 8) == (volume, xid):
                check_block(page)
                if page[704:709] != b'Data\0':
                    raise ValueError('Expected a volume named Data')
                ids.append(uuid.UUID(bytes=bytes(page[240:256])))
    if len(ids) != 1 or not ids[0].int:
        raise ValueError('Missing or ambiguous current Data volume')
    return str(ids[0]).upper(), size
