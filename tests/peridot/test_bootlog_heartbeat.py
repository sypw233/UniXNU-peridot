import contextlib
import importlib.util
import io
from pathlib import Path
import struct
import tempfile
import unittest
import zlib


ROOT = Path(__file__).resolve().parents[2]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


reader = load('read_sheng_log_heartbeat', ROOT / 'scripts/read-sheng-log.py')


def heartbeat_record(
    *,
    boot_id=0x1122334455667788,
    seq=1,
    round_=7,
    phase=2,
    uptime=14,
    errors=0,
    io_status=1,
    stage=5,
    flags=0,
    corrupt=False,
):
    raw = bytearray(
        reader.HEARTBEAT.pack(
            b'SHBTLG01',
            1,
            64,
            boot_id,
            seq,
            round_,
            phase,
            uptime,
            errors,
            io_status,
            stage,
            flags,
            0,
        )
    )
    crc = zlib.crc32(raw[:-4]) & 0xffffffff
    struct.pack_into('<I', raw, 60, crc ^ (0x12345678 if corrupt else 0))
    return bytes(raw)


def log_window(blocks=8192, boot_id=0x1122334455667788, tag=b'peridot'):
    blob = bytearray(blocks * 4096)
    header_bytes = (
        reader.HEADER.size
        + reader.EXPORT.size
        + reader.EXPORT3.size
        + reader.DIAG4.size
        + reader.PHASE4.size
    )
    packed = reader.HEADER.pack(
        b'SHLOG001',
        4,
        header_bytes,
        boot_id,
        12345,
        blocks,
        1,
        2,
        12,
        3,
        2,
        10,
        1,
        17,
        8,
        1,
        0,
        0,
        2,
        tag.ljust(32, b'\0'),
    )
    blob[:len(packed)] = packed
    at = reader.HEADER.size
    blob[at:at + reader.EXPORT.size] = reader.EXPORT.pack(0, 0, 0, 0)
    at += reader.EXPORT.size
    blob[at:at + reader.EXPORT3.size] = reader.EXPORT3.pack(0)
    at += reader.EXPORT3.size
    blob[at:at + reader.DIAG4.size] = reader.DIAG4.pack(0, 0)
    at += reader.DIAG4.size
    blob[at:at + reader.PHASE4.size] = reader.PHASE4.pack(6, 8, 17, 1)
    blob[4096:4096 + 12] = b'hello world\n'
    blob[33 * 4096:33 * 4096 + 5] = b'slot\n'
    return blob


def put_heartbeat(blob, block, record):
    at = block * 4096
    blob[at:at + len(record)] = record


class BootLogHeartbeatReaderTest(unittest.TestCase):
    def test_old_log_without_heartbeat_stays_compatible(self):
        blob = bytes(log_window())
        self.assertIsNone(reader.heartbeat(blob, 0x1122334455667788))
        with tempfile.TemporaryDirectory() as directory:
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                run = reader.decode(blob, Path(directory))
            self.assertEqual(
                (run / 'heartbeat.txt').read_text(),
                'present=0\nsource=heartbeat\n',
            )
            self.assertIn('heartbeat=none', output.getvalue())
            phase = (run / 'phase.txt').read_text()
            self.assertIn('source=header', phase)
            self.assertIn('heartbeat_present=0', phase)

    def test_decode_reports_newest_ping_pong_record(self):
        blob = log_window()
        put_heartbeat(blob, 8177, heartbeat_record(seq=41, stage=5))
        put_heartbeat(
            blob, 8178,
            heartbeat_record(
                seq=42, round_=21, phase=4, uptime=42, errors=1,
                io_status=2, stage=12, flags=5,
            ),
        )
        with tempfile.TemporaryDirectory() as directory:
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                run = reader.decode(bytes(blob), Path(directory))
            report = (run / 'heartbeat.txt').read_text()
            for expected in (
                'present=1',
                'source=heartbeat',
                'block=8178',
                'boot_id=1234605616436508552',
                'seq=42',
                'round=21',
                'phase=4',
                'phase_name=msg_write',
                'stage=12',
                'stage_name=msg_write_busy',
                'uptime_s=42',
                'errors=1',
                'io_status=2',
                'flags=5',
            ):
                self.assertIn(expected, report)
            phase = (run / 'phase.txt').read_text()
            self.assertIn('source=header', phase)
            self.assertIn('heartbeat_present=1', phase)
            self.assertIn('heartbeat_seq=42', phase)
            self.assertIn('heartbeat_stage_name=msg_write_busy', phase)
            self.assertIn('heartbeat_uptime_s=42', phase)
            self.assertIn('heartbeat_io_status=2', phase)
            summary = output.getvalue()
            self.assertIn('heartbeat=seq:42 stage:msg_write_busy', summary)
            self.assertIn('round:21 phase:msg_write uptime:42s io:2 errors:1 block:8178', summary)

    def test_crc_corrupt_newest_block_falls_back_to_other_block(self):
        blob = log_window()
        put_heartbeat(blob, 8177, heartbeat_record(seq=90, stage=24))
        put_heartbeat(blob, 8178, heartbeat_record(seq=91, stage=15, corrupt=True))
        record = reader.heartbeat(bytes(blob), 0x1122334455667788)
        self.assertIsNotNone(record)
        self.assertEqual(record['seq'], 90)
        self.assertEqual(record['block'], 8177)
        self.assertEqual(record['stage'], 24)

    def test_record_from_another_boot_is_ignored(self):
        blob = log_window(boot_id=0xaaaaaaaaaaaaaaaa)
        put_heartbeat(
            blob, 8177,
            heartbeat_record(boot_id=0xbbbbbbbbbbbbbbbb, seq=123),
        )
        self.assertIsNone(
            reader.heartbeat(bytes(blob), 0xaaaaaaaaaaaaaaaa),
        )

    def test_headerless_recovery_reads_tail_heartbeat_by_sequence(self):
        blob = bytearray(8192 * 4096)
        slot = b'#slot 0 t=2s tag=recovered\nlatest slot\n'
        blob[33 * 4096:33 * 4096 + len(slot)] = slot
        put_heartbeat(blob, 8177, heartbeat_record(boot_id=1, seq=77, stage=21))
        put_heartbeat(blob, 8178, heartbeat_record(boot_id=2, seq=76, stage=14))
        with tempfile.TemporaryDirectory() as directory:
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                run = reader.decode(bytes(blob), Path(directory))
            report = (run / 'heartbeat.txt').read_text()
            self.assertIn('present=1', report)
            self.assertIn('block=8177', report)
            self.assertIn('seq=77', report)
            self.assertIn('stage_name=sync_error', report)
            self.assertIn('recovered_header=True', (run / 'header.txt').read_text())
            self.assertIn('heartbeat=seq:77 stage:sync_error', output.getvalue())


class BootLogHeartbeatSourceTest(unittest.TestCase):
    def setUp(self):
        self.source = (ROOT / 'package/BootLog.c').read_text()

    def test_heartbeat_is_static_ping_pong_without_dynamic_allocation_or_recursion(self):
        self.assertIn('LogHeartbeatFirst = 8177', self.source)
        self.assertIn('LogHeartbeatBlocks = 2', self.source)
        self.assertIn('sizeof(struct boot_log_heartbeat_record) == LogHeartbeatRecordBytes', self.source)
        self.assertIn(
            'static uint8_t boot_log_heartbeat_buffer[LogBlock] __attribute__((aligned(LogBlock)));',
            self.source,
        )
        helper = self.source[
            self.source.index('static void boot_log_heartbeat_emit('):
            self.source.index('static uint32_t boot_log_heartbeat_phase_stage(')
        ]
        self.assertIn('__atomic_exchange_n(&boot_log_heartbeat_busy', helper)
        self.assertIn('native_ufs_log_write(LogHeartbeatFirst + ((seq - 1u) & 1u), 1,', helper)
        self.assertIn('native_ufs_log_sync()', helper)
        self.assertNotIn('boot_log_phase_set', helper)
        for forbidden in ('IOMalloc', 'IOFree', 'malloc', 'free('):
            self.assertNotIn(forbidden, helper)

    def test_writer_records_phase_and_ufs_result_boundaries(self):
        writer = self.source[
            self.source.index('static void writer('):
            self.source.index('void boot_log_panic_flush')
        ]
        for stage in (
            'LogHeartbeatStageWriterReady',
            'LogHeartbeatStageComposeDone',
            'LogHeartbeatStageSlotWriteOk',
            'LogHeartbeatStageSlotWriteBusy',
            'LogHeartbeatStageSlotWriteError',
            'LogHeartbeatStageMsgCopyDone',
            'LogHeartbeatStageMsgWriteOk',
            'LogHeartbeatStageMsgWriteBusy',
            'LogHeartbeatStageMsgWriteError',
            'LogHeartbeatStageHeaderWriteOk',
            'LogHeartbeatStageHeaderWriteBusy',
            'LogHeartbeatStageHeaderWriteError',
            'LogHeartbeatStageSyncOk',
            'LogHeartbeatStageSyncBusy',
            'LogHeartbeatStageSyncError',
            'LogHeartbeatStageSyncSkipped',
            'LogHeartbeatStageSleepDone',
        ):
            self.assertIn(stage, writer)
        self.assertEqual(writer.count('native_ufs_log_write('), 3)
        self.assertEqual(writer.count('if (io_status == PERIDOT_UFS_IO_BUSY)'), 2)
        phase = self.source[
            self.source.index('static void boot_log_phase_set('):
            self.source.index('\n}', self.source.index('static void boot_log_phase_set('))
        ]
        self.assertIn('boot_log_heartbeat_phase(', phase)
        self.assertNotIn('native_ufs_log_write', phase)
        self.assertNotIn('native_ufs_log_sync', phase)

    def test_process_worker_samples_short_boot_tasks_rapidly(self):
        worker = (ROOT / 'package/BootProcessWorker.c').read_text()
        for fragment in (
            'enum { RapidSamples = 300, RapidPeriodMs = 100 };',
            'if (!boot_process_rapid_active && nprocs > 1)',
            'boot_process_rapid_active = 1;',
            'boot_process_rapid_passes < RapidSamples',
            'rapid ? RapidPeriodMs : 2000',
        ):
            self.assertIn(fragment, worker)

    def test_ring_only_slot_includes_read_only_process_probe_summary(self):
        compose = self.source[
            self.source.index('static size_t compose_process_probe('):
            self.source.index('static size_t compose(', self.source.index('static size_t compose_process_probe('))
        ]
        self.assertIn(
            '[process probe] passes=%u seen=%u attempts=%u busy=%u rows=%u rapid=%u/%u',
            compose,
        )
        for name in (
            'boot_process_rows',
            'boot_process_passes',
            'boot_process_seen',
            'boot_process_attempts',
            'boot_process_busy',
            'boot_process_rapid_passes',
            'boot_process_rapid_active',
            'boot_process_snapshot',
        ):
            self.assertIn(name, compose)
        self.assertIn(
            'if (&boot_process_snapshot) boot_process_snapshot();', compose
        )
        self.assertNotIn('IOLock', compose)
        self.assertNotIn('IOSleep', compose)
        self.assertIn('at = compose_process_probe(out, at, cap);', self.source)
        self.assertIn('!strncmp(text + in, "[process probe]", 15)', self.source)


if __name__ == '__main__':
    unittest.main()
