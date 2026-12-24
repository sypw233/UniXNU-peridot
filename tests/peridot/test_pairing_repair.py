import importlib.util
from pathlib import Path
import sys
import unittest


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'kits' / 'XnuPrelink'))
spec = importlib.util.spec_from_file_location(
    'repair_pairing_map', ROOT / 'scripts' / 'repair-pairing-map.py'
)
repair = importlib.util.module_from_spec(spec)
spec.loader.exec_module(repair)


class FakeImage:
    def __init__(self, strings=None):
        self.strings = strings or {}

    def cstring(self, address):
        return self.strings.get(address)


class FakeSide:
    def __init__(
        self,
        functions=None,
        starts=None,
        symbols=None,
        mapped=None,
        sections=None,
        strings=None,
        exec_ranges=None,
    ):
        self.functions = functions or {}
        self.starts = sorted(starts if starts is not None else self.functions)
        self.symbol_names = symbols or {}
        self.mapped = mapped or [(0, 0x100000)]
        self.sections = sections or {}
        self.image = FakeImage(strings)
        self.exec_ranges = exec_ranges or [(0, 0x100000)]

    def in_exec(self, address):
        return any(start <= address < end for start, end in self.exec_ranges)

    def in_mapped(self, address):
        return any(start <= address < end for start, end in self.mapped)

    def section_of(self, address):
        return self.sections.get(address, '?')

    def name_at(self, address):
        names = self.symbol_names.get(address)
        if names:
            return min(names), 0
        lower = [value for value in self.symbol_names if value <= address]
        if not lower:
            return None, 0
        base = max(lower)
        if address - base > 0x10000:
            return None, 0
        return min(self.symbol_names[base]), address - base


class PairingRepairTest(unittest.TestCase):
    def test_common_key_uses_fresh_address_including_anonymous_cstring(self):
        original = FakeSide(mapped=[(0x1000, 0x2000)])
        native = FakeSide(mapped=[(0x8000, 0xa000)])
        pin = {
            'functions': {},
            'data': {
                '0x1000': {
                    'native': '0x9000',
                    'name': None,
                    'how': 'refs',
                    'sections': ['__TEXT,__cstring', '__TEXT,__cstring'],
                },
            },
        }
        fresh = {
            'functions': {},
            'data': {
                '0x1000': {
                    'native': '0x9000',
                    'name': None,
                    'how': 'refs',
                    'sections': ['__TEXT,__cstring', '__TEXT,__cstring'],
                },
            },
            'stats': {},
        }
        merged, unresolved = repair.merge_maps(pin, fresh, original, native)
        self.assertEqual([], unresolved)
        self.assertEqual('0x9000', merged['data']['0x1000']['native'])

    def test_pin_only_function_is_resolved_to_a_current_function_start(self):
        original = FakeSide(
            functions={0x1000: {'digest': 'same', 'refs': []}},
            starts=[0x1000],
        )
        native = FakeSide(
            functions={0xa000: {'digest': 'same', 'refs': []}},
            starts=[0xa000],
            symbols={0xa000: ['_moved']},
        )
        pin = {
            'functions': {
                '0x1000': {
                    'native': '0x9000',
                    'name': '_moved',
                    'addend': 0,
                    'how': 'restored-reference-symbol',
                },
            },
            'data': {},
        }
        fresh = {'functions': {}, 'data': {}, 'stats': {}}
        merged, unresolved = repair.merge_maps(pin, fresh, original, native)
        self.assertEqual([], unresolved)
        self.assertEqual('0xa000', merged['functions']['0x1000']['native'])

    def test_wrong_cstring_symbol_is_replaced_by_unique_content(self):
        original = FakeSide(
            mapped=[(0x1000, 0x2000)],
            strings={0x1000: 'daemon.core-analytics-events'},
        )
        native = FakeSide(
            mapped=[(0xa000, 0xb000)],
            symbols={0x9000: ['_verified_root_key']},
            sections={0xa000: '__TEXT,__cstring'},
            strings={0xa000: 'daemon.core-analytics-events'},
        )
        record = {
            'native': '0x9000',
            'name': '_verified_root_key',
            'how': 'restored-refs',
            'sections': ['__TEXT,__cstring', '__TEXT,__cstring'],
        }
        candidate, method = repair.resolve_pin_data(
            0x1000, record, original, native, repair._name_index(native), {},
            content={0xa000}, suffixes=set(),
        )
        self.assertEqual(0xa000, candidate)
        self.assertEqual('content', method)

    def test_ref_votes_use_majority_and_reject_wrong_string_symbol(self):
        original = FakeSide(
            mapped=[(0x1000, 0x2000)],
            strings={0x1000: 'format'},
        )
        native = FakeSide(
            mapped=[(0xa000, 0xb000)],
            sections={0xa000: '__TEXT,__os_log', 0xa100: '__TEXT,__os_log'},
            strings={0xa000: 'format', 0xa100: 'other'},
        )
        record = {
            'native': '0x9000',
            'name': '_verified_root_key',
            'how': 'restored-refs',
            'sections': ['__TEXT,__os_log', '__TEXT,__os_log'],
        }
        candidate, method = repair.resolve_pin_data(
            0x1000, record, original, native, repair._name_index(native),
            {0x1000: {0xa000: 2, 0xa100: 1}},
            content={0xa000}, suffixes=set(),
        )
        self.assertEqual(0xa000, candidate)
        self.assertEqual('refs', method)

        with self.assertRaises(ValueError):
            repair.resolve_pin_data(
                0x1000, record, original, native, repair._name_index(native),
                {}, content=set(), suffixes=set(),
            )

    def test_changed_source_path_uses_unique_suffix(self):
        original = FakeSide(
            mapped=[(0x1000, 0x2000)],
            strings={0x1000: '/Library/Caches/build/Sources/xnu/bsd/kern/kpi_mbuf.c'},
        )
        native = FakeSide(
            mapped=[(0xa000, 0xb000)],
            sections={0xa000: '__TEXT,__cstring'},
            strings={0xa000: '/home/build/xnu-work/bsd/kern/kpi_mbuf.c'},
        )
        record = {
            'native': '0x9000',
            'name': '_sysctl_bootobjectspath.kAsciiHexChars',
            'how': 'restored-refs',
            'sections': ['__TEXT,__cstring', '__TEXT,__cstring'],
        }
        candidate, method = repair.resolve_pin_data(
            0x1000, record, original, native, repair._name_index(native), {},
            content=set(), suffixes={0xa000},
        )
        self.assertEqual(0xa000, candidate)
        self.assertEqual('content-suffix', method)

    def test_non_cstring_unique_symbol_can_move_within_its_section(self):
        original = FakeSide(mapped=[(0x1000, 0x2000)])
        native = FakeSide(
            mapped=[(0xa000, 0xb000)],
            symbols={0xa000: ['_crc32_tab']},
            sections={0xa000: '__TEXT,__const'},
        )
        record = {
            'native': '0xa020',
            'name': '_crc32_tab',
            'how': 'restored-refs',
            'sections': ['__TEXT,__const', '__TEXT,__const'],
        }
        candidate, method = repair.resolve_pin_data(
            0x1000, record, original, native, repair._name_index(native), {},
            content=set(), suffixes=set(),
        )
        self.assertEqual(0xa000, candidate)
        self.assertEqual('symbol', method)

    def test_auth_got_targets_must_resolve_to_native_starts_and_mapped_data(self):
        original = FakeSide(
            functions={0x1000: {'digest': 'f', 'refs': []}},
            starts=[0x1000],
            mapped=[(0x1000, 0x3000)],
        )
        native = FakeSide(
            functions={0xa000: {'digest': 'f', 'refs': []}},
            starts=[0xa000],
            mapped=[(0xa000, 0xc000)],
        )
        payload = {
            'functions': {'0x1000': {'native': '0xa000'}},
            'data': {'0x2000': {'native': '0xb000'}},
        }
        report = repair.verify_map(
            payload, original, native,
            [(0x5000, 0x1000), (0x5010, 0x2000), (0x5020, 0x2500)],
        )
        self.assertEqual(1, report['auth_got_function_targets'])
        self.assertEqual(1, report['auth_got_data_targets'])
        self.assertEqual(1, report['auth_got_unmapped_kernel_targets'])
        self.assertEqual(0, report['auth_got_bad'])

        payload['functions']['0x1000']['native'] = '0xa001'
        with self.assertRaises(ValueError):
            repair.verify_map(payload, original, native, [(0x5000, 0x1000)])


if __name__ == '__main__':
    unittest.main()
