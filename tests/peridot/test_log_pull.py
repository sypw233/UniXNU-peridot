"""Exercise persistent-log collection without contacting a device."""
import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    'peridot_log_puller_under_test', ROOT / 'scripts/pull-peridot-log.py')
puller = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(puller)


class LogPullTest(unittest.TestCase):
    def test_adb_commands_have_a_deadline(self):
        completed = subprocess.CompletedProcess([], 0, b'0\n', b'')
        with patch.object(puller.subprocess, 'run', return_value=completed) as run:
            self.assertEqual(puller.adb('test', 'shell', 'id -u'), '0\n')
        self.assertEqual(run.call_args.kwargs['timeout'], 30)

    def test_timeout_is_not_retried_or_ignored(self):
        with patch.object(puller.subprocess, 'run',
                          side_effect=subprocess.TimeoutExpired('adb', 30)) as run:
            with self.assertRaises(subprocess.TimeoutExpired):
                puller.adb('test', 'shell', 'id -u', check=False)
        self.assertEqual(run.call_count, 1)

    def test_failed_read_never_accepts_a_leftover_remote_file(self):
        with patch.object(puller, 'adb', side_effect=RuntimeError('dd failed')) as adb:
            with self.assertRaisesRegex(RuntimeError, 'dd failed'):
                puller.copy_region('test', False, '/dev/block/by-name/unixnu',
                                   1, 1, Path('unused.bin'), '/tmp/old-log.bin')
        self.assertEqual(adb.call_count, 1)
        self.assertTrue(adb.call_args.kwargs['check'])

    def test_incorrect_remote_length_stops_before_pull(self):
        with patch.object(puller, 'adb', side_effect=['', '3']) as adb:
            with self.assertRaisesRegex(RuntimeError, 'expected 4096'):
                puller.copy_region('test', False, '/dev/block/by-name/unixnu',
                                   1, 1, Path('unused.bin'), '/tmp/log.bin')
        self.assertEqual(adb.call_count, 2)

    def test_successful_read_is_bounded_and_checks_host_length(self):
        with tempfile.TemporaryDirectory() as directory:
            destination = Path(directory) / 'window.bin'

            def reply(serial, *args, **kwargs):
                if args[0] == 'pull':
                    destination.write_bytes(bytes(4096))
                if args[0] == 'shell' and 'stat -c' in args[1]:
                    return '4096'
                return ''

            with patch.object(puller, 'adb', side_effect=reply) as adb:
                puller.copy_region('test', False, '/dev/block/by-name/unixnu',
                                   1, 1, destination, '/tmp/log.bin')
            calls = adb.call_args_list
            self.assertEqual(calls[2].args[1], 'pull')
            self.assertEqual(calls[2].kwargs['timeout'], 90)
            self.assertEqual(destination.stat().st_size, 4096)

    def test_short_host_read_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            destination = Path(directory) / 'window.bin'
            destination.write_bytes(b'partial')
            with patch.object(puller, 'adb', side_effect=['', '4096', '', '']):
                with self.assertRaisesRegex(RuntimeError, 'short host read'):
                    puller.copy_region('test', False, '/dev/block/by-name/unixnu',
                                       1, 1, destination, '/tmp/log.bin')


if __name__ == '__main__':
    unittest.main()
