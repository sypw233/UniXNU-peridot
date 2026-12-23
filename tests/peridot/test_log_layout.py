import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


puller = load('pull_peridot_log', ROOT / 'scripts/pull-peridot-log.py')
reader = load('read_sheng_log', ROOT / 'scripts/read-sheng-log.py')


class LogLayoutTest(unittest.TestCase):
    @unittest.skipUnless(
        (ROOT / 'out/peridot-24g-live/plan.json').is_file()
        and (ROOT / 'out/artifacts/host-only/userdata/userdata-root.json').is_file(),
        'requires the local peridot partition plan and root report',
    )
    def test_unixnu_tail_does_not_touch_android_userdata_or_root(self):
        layout = puller.load_layout(ROOT / 'out/peridot-24g-live/plan.json')
        checked = puller.validate_layout(
            layout,
            ROOT / 'out/artifacts/host-only/userdata/userdata-root.json',
        )
        self.assertEqual(layout['first'], 55658240)
        self.assertEqual(layout['last'], 61949695)
        self.assertEqual(checked['log_relative_lba'], layout['blocks'] - 8192)
        self.assertEqual(checked['log_absolute_lba'], layout['last'] + 1 - 8192)
        self.assertLessEqual(
            checked['export_relative_lba'] + 65536,
            checked['log_relative_lba'],
        )
        self.assertLessEqual(
            checked['root_image_blocks'] + 1024,
            checked['export_relative_lba'],
        )

    def test_decoder_reads_v4_window(self):
        blocks = 64
        blob = bytearray(blocks * 4096)
        tag = b'peridot-test\0'
        hdr = reader.HEADER.pack(
            b'SHLOG001', 4, reader.HEADER.size, 0x1234,
            12345, blocks, 1, 2, 12, 3, 2, 10, 1,
            7, 1, 0, 0, 0, 2, tag.ljust(32, b'\0'),
        )
        blob[:len(hdr)] = hdr
        at = reader.HEADER.size
        blob[at:at + reader.EXPORT.size] = reader.EXPORT.pack(0, 0, 0, 0)
        at += reader.EXPORT.size
        blob[at:at + reader.EXPORT3.size] = reader.EXPORT3.pack(0)
        at += reader.EXPORT3.size
        blob[at:at + reader.DIAG4.size] = reader.DIAG4.pack(0, 0)
        blob[4096:4096 + 12] = b'hello world\n'
        blob[3 * 4096:3 * 4096 + 5] = b'slot\n'
        with tempfile.TemporaryDirectory() as directory:
            run = reader.decode(bytes(blob), Path(directory))
            self.assertEqual((run / 'msgbuf.txt').read_bytes(), b'hello world\n')
            self.assertEqual((run / 'latest.txt').read_text(), 'slot\n')
            header = reader.header(bytes(blob))
            self.assertEqual(header['magic'], b'SHLOG001')
            self.assertEqual(header['first_lba'], 12345)
            self.assertEqual(header['state'], 2)

    def test_decoder_reads_v4_phase_extension(self):
        blocks = 64
        blob = bytearray(blocks * 4096)
        tag = b'peridot-phase\0'
        header_bytes = (
            reader.HEADER.size
            + reader.EXPORT.size
            + reader.EXPORT3.size
            + reader.DIAG4.size
            + reader.PHASE4.size
        )
        hdr = reader.HEADER.pack(
            b'SHLOG001', 4, header_bytes, 0x5678,
            23456, blocks, 1, 2, 12, 3, 2, 10, 1,
            17, 8, 1, 0, 0, 2, tag.ljust(32, b'\0'),
        )
        blob[:len(hdr)] = hdr
        at = reader.HEADER.size
        blob[at:at + reader.EXPORT.size] = reader.EXPORT.pack(0, 0, 0, 0)
        at += reader.EXPORT.size
        blob[at:at + reader.EXPORT3.size] = reader.EXPORT3.pack(0)
        at += reader.EXPORT3.size
        blob[at:at + reader.DIAG4.size] = reader.DIAG4.pack(0, 0)
        at += reader.DIAG4.size
        blob[at:at + reader.PHASE4.size] = reader.PHASE4.pack(6, 8, 17, 1)
        with tempfile.TemporaryDirectory() as directory:
            header = reader.header(bytes(blob))
            self.assertEqual(header['phase'], 6)
            self.assertEqual(header['phase_round'], 8)
            self.assertEqual(header['phase_uptime'], 17)
            self.assertEqual(header['phase_errors'], 1)
            run = reader.decode(bytes(blob), Path(directory))
            phase = (run / 'phase.txt').read_text()
            self.assertIn('source=header', phase)
            self.assertIn('phase_name=sync', phase)
            self.assertIn('round=8', phase)
            self.assertIn('uptime_s=17', phase)
            self.assertIn('errors=1', phase)

    def test_decoder_recovers_when_header_block_was_not_committed(self):
        blob = bytearray(128 * 4096)
        msg = b'kernel messages survived\n'
        blob[4096:4096 + len(msg)] = msg
        first = b'#slot 0 t=0s tag=recovered\n'
        second = b'#slot 1 t=2s tag=recovered\nlatest slot\n'
        blob[33 * 4096:33 * 4096 + len(first)] = first
        blob[49 * 4096:49 * 4096 + len(second)] = second
        self.assertEqual(blob[:8], b'\0' * 8)
        rebuilt = reader.recover_header(bytes(blob))
        self.assertIsNotNone(rebuilt)
        recovered_header = reader.header(rebuilt + bytes(blob[4096:]))
        self.assertEqual(recovered_header['magic'], b'SHLOG001')
        self.assertEqual(recovered_header['state'], 6)
        self.assertEqual(recovered_header['slots_written'], 2)
        self.assertEqual(recovered_header['uptime_s'], 2)
        self.assertEqual(recovered_header['tag'].split(b'\0')[0], b'recovered')
        with tempfile.TemporaryDirectory() as directory:
            run = reader.decode(bytes(blob), Path(directory))
            self.assertEqual((run / 'msgbuf.txt').read_bytes(), msg)
            self.assertEqual(
                (run / 'latest.txt').read_text(),
                '#slot 1 t=2s tag=recovered\nlatest slot\n',
            )
            self.assertEqual((run / 'log-headerless.bin').read_bytes(), bytes(blob))
            self.assertIn(
                'recovered_header=True',
                (run / 'header.txt').read_text(),
            )

    def test_host_decoder_unpacks_ring_only_diagnostic_export(self):
        name = b'kernel.rings.txt'
        text = b'#slot 3 t=65s tag=\nUF present=1 ready=1 poisoned=0\n'
        raw = (
            b'M2VCACH1'
            + struct.pack('<I', 1)
            + b'/'
            + struct.pack('<I', 1)
            + struct.pack('<IIIIQ', len(name), 0o100644, 0, 0, len(text))
            + name
            + text
        )
        blob = b'SHEXR001' + struct.pack('<II', len(raw), 0) + raw
        with tempfile.TemporaryDirectory() as directory:
            run = Path(directory)
            reader.unpack_export(blob, run, name='diag')
            self.assertEqual(
                (run / 'diag/files/kernel.rings.txt').read_bytes(),
                text,
            )
            manifest = (run / 'diag/manifest.json').read_text()
            self.assertIn('"directory": "/"', manifest)
            self.assertIn('"path": "kernel.rings.txt"', manifest)


if __name__ == '__main__':
    unittest.main()
