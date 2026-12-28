"""Chained fixups with weak-import binds resolve local definitions and resolved pointers."""
import struct
import unittest

from kc_image import (Image, LC_DYLD_CHAINED_FIXUPS, LC_SEGMENT_64, LC_SYMTAB,
                      PTR_ARM64E_KERNEL)

BASE = 0xFFFFFFF000000000
PAGE = 0x4000
SIZE = 0x10000
CHAIN_OFFSET = 0x2000


def image_with_weak_import_chain():
    data = bytearray(SIZE)
    struct.pack_into('<6I', data, 0, 0xfeedfacf, 0x100000c, 0, 2, 3, 0)
    # LC_SEGMENT_64, no sections, maps the whole file at BASE.
    struct.pack_into('<II16s4Q', data, 32, LC_SEGMENT_64, 72, b'__TEXT', BASE, SIZE, 0, SIZE)
    struct.pack_into('<IIII', data, 104, LC_DYLD_CHAINED_FIXUPS, 16, 0x100, 0x100)
    struct.pack_into('<IIIIII', data, 120, LC_SYMTAB, 24, 0x300, 1, 0x310, 16)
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
    data[fixups + symbols_off:fixups + symbols_off + 9] = b'\0_defined'
    # One defined section symbol at BASE+0x40.
    struct.pack_into('<IBBHQ', data, 0x300, 1, 0x0e, 1, 0, BASE + 0x40)
    data[0x311:0x31a] = b'_defined\0'
    # First site is an authenticated bind to import 0 with next step 2; second is a resolved pointer.
    struct.pack_into('<Q', data, CHAIN_OFFSET,
                     (1 << 63) | (1 << 62) | (2 << 51) | (0x1234 << 32))
    struct.pack_into('<Q', data, CHAIN_OFFSET + 8, 0x40)
    return bytes(data)


class ChainedFixupTests(unittest.TestCase):
    def test_resolve_weak_import_bind_and_keep_resolved_pointer(self):
        image = Image(image_with_weak_import_chain())
        self.assertEqual(image.fixups(), {
            BASE + CHAIN_OFFSET: (BASE + 0x40, 1, 0, 0x1234, 0),
            BASE + CHAIN_OFFSET + 8: (BASE + 0x40, 0, None, None, None),
        })


if __name__ == '__main__':
    unittest.main()