import unittest
from unittest.mock import Mock

from check_bootlog_linkage import check_linkage


class BootLogLinkageTest(unittest.TestCase):
    def setUp(self):
        self.names = {
            '_boot_log_tick': 0x1000,
            '_native_source_storage_start': 0x2000,
            '_kernel_thread_start_priority': 0x3000,
            '_boot_log_started': 0x4000,
            '_boot_log_state': 0x4008,
            '_boot_log_rounds': 0x4010,
            '_native_ufs_log_open': 0x5000,
        }
        self.image = Mock()
        self.image.symbols.side_effect = lambda: {
            pc: [name] for name, pc in self.names.items()
        }
        self.image.function_starts.return_value = [
            0x1000, 0x1020, 0x2000, 0x2020, 0x3000, 0x3020
        ]
        self.image.read.side_effect = lambda pc, size: b'\x1f\x20\x03\xd5' * (size // 4)
        self.calls = {
            0x1000: [(0x1008, 0x3000, True)],
            0x2000: [(0x2008, 0x1000, True)],
        }
        self.scan = lambda code, start: (self.calls[start], [])

    def test_real_writer_is_called(self):
        result = check_linkage(self.image, self.scan)
        self.assertEqual(result, {'boot_log_tick': '0x1000', 'storage_call': '0x2008'})

    def test_missing_strong_implementation(self):
        del self.names['_boot_log_started']
        with self.assertRaisesRegex(ValueError, 'Missing BootLog implementation'):
            check_linkage(self.image, self.scan)

    def test_single_instruction_placeholder(self):
        self.image.function_starts.return_value = [0x1000, 0x1004, 0x2000, 0x2020]
        with self.assertRaisesRegex(ValueError, 'placeholder'):
            check_linkage(self.image, self.scan)

    def test_immediate_return_placeholder(self):
        self.image.read.return_value = bytes.fromhex('c0035fd6') + bytes(28)
        self.image.read.side_effect = None
        with self.assertRaisesRegex(ValueError, 'immediately returns'):
            check_linkage(self.image, self.scan)

    def test_writer_must_create_thread(self):
        self.calls[0x1000] = []
        with self.assertRaisesRegex(ValueError, 'thread creation'):
            check_linkage(self.image, self.scan)

    def test_storage_must_call_writer(self):
        self.calls[0x2000] = []
        with self.assertRaisesRegex(ValueError, 'SourceStorage does not call'):
            check_linkage(self.image, self.scan)

    def test_non_call_branch_is_not_accepted(self):
        self.calls[0x2000] = [(0x2008, 0x1000, False)]
        with self.assertRaisesRegex(ValueError, 'SourceStorage does not call'):
            check_linkage(self.image, self.scan)


if __name__ == '__main__':
    unittest.main()
