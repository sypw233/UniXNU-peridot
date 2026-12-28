"""Chained fixups with unresolved weak imports still expose resolved image pointers."""
import struct
import unittest

from kc_image import Image, LC_DYLD_CHAINED_FIXUPS, LC_SEGMENT_64, PTR_ARM64E_KERNEL

BASE = 0xFFFFFFF000000000
PAGE = 0x4000
SIZE = 0x10000
CHAIN_OFFSET = 0x2000


def image_with_weak_import_chain():
    data = bytearray(SIZE)
    struct.pack_into('<6I', data, 0, 0xfeedfacf, 0x100000c, 0, 2, 2, 0)
    # LC_SEGMENT_64, no sections, maps the whole file at BASE.
    struct.pack_into('<II16s4Q', data, 32, LC_SEGMENT_64, 72, b'__TEXT', BASE, SIZE, 0, SIZE)
    struct.pack_into('<IIII', data, 32 + 72, LC_DYLD_CHAINED_FIXUPS, 16, 0x100, 0x100)
    fixups = 0x100
    starts = 24
    imports_off = 56
    symbols_off = 60
    # Header, one starts record, one import, one symbol.
    struct.pack_into('<7I', data, fixups, 0, starts, imports_off, symbols_off, 1, 1, 0)
    struct.pack_into('<II', data, fixups + starts, 1, 8)
    record = fixups + starts + 8
    struct.pack_into('<IHHQIH', data, record, 24, PAGE, PTR_ARM64E_KERNEL, 0, 0, 1)
    struct.pack_into('<H', data, record + 22, CHAIN_OFFSET)
    struct.pack_into('<I', data, fixups + imports_off, 0x2fd)
    data[fixups + symbols_off] = 0
    data[fixups + symbols_off + 1:fixups + symbols_off + 7] = b'_weak\0'
    # First site is a bind (bit 62) to import 1 with next step 2; second is a resolved pointer.
    struct.pack_into('<Q', data, CHAIN_OFFSET, (1 << 62) | (2 << 51) | 1)
    struct.pack_into('<Q', data, CHAIN_OFFSET + 8, 0x40)
    return bytes(data)


class ChainedFixupTests(unittest.TestCase):
    def test_skip_weak_import_bind_and_keep_resolved_pointer(self):
        image = Image(image_with_weak_import_chain())
        self.assertEqual(image.fixups(), {
            BASE + CHAIN_OFFSET + 8: (BASE + 0x40, 0, None, None, None),
        })


if __name__ == '__main__':
    unittest.main()