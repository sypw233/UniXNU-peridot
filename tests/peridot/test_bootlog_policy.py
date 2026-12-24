import importlib.util
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))
try:
    from unixnu.config import parse_config
except ModuleNotFoundError:
    parse_config = None


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


builder = load(
    'build_sheng_source_storage',
    ROOT / 'scripts/build-sheng-source-storage.py',
)
trace_report = load(
    'peridot_trace_report_watchdog',
    ROOT / 'scripts/peridot-trace-report.py',
)


def log_policy_sources():
    root_commands = '''struct HardwareTransferPort {
};
static IOReturn hostSubmit(void)
{
  if (read32 (gHost.hc, 0x58) != 0) {
    gHost.poisoned = true;
    gHost.ready = false;
    return kIOReturnBusy;
  }
  if (read32 (gHost.hc, 0x20) & kUfsFatalStatus) {
    gHost.poisoned = true;
    gHost.ready = false;
    return kIOReturnIOError;
  }
  if (end != UfsTransferEnd::Completed) {
    gHost.poisoned = true;
    gHost.ready = false;
    return kIOReturnTimeout;
  }
}
static bool hostClearUcd (void)
{
  if (read32 (gHost.hc, 0x58) != 0) {
    gHost.poisoned = true;
    gHost.ready = false;
    return false;
  }
  if (read32 (gHost.hc, 0x20) & kUfsFatalStatus) {
    gHost.poisoned = true;
    gHost.ready = false;
    return false;
  }
  return true;
}
static IOReturn hostProtocolError (uint32_t reason)
{
  gHost.ready = false;
  gHost.poisoned = true;
  return kIOReturnIOError;
}
// Set once by the panic path
old implementation
'''
    ufs = '''#include "RootDiagnostics.h"
#include "RootCommands.h"
static IOReturn recordTransport (IOReturn result, uint32_t ocs)
{
  gRootDiagnostic.result = static_cast<uint32_t> (result);
  gRootDiagnostic.ocs = ocs;
  if (result != kIOReturnSuccess && gRootDiagnosticEnabled) {
    gRootDiagnostic.hcs = 0;
  }
  return result;
}
extern "C" int native_ufs_log_write (uint64_t rel, uint32_t blocks, const void *src)
{
  if (hostWrite4k (0, gLogRegionFirst + rel, chunk, src) != kIOReturnSuccess) return 0;
  return 1;
}
extern "C" int native_ufs_export_write (uint64_t rel, uint32_t blocks, const void *src)
{
  if (hostWrite4k (0, base + rel, chunk, src) != kIOReturnSuccess) return 0;
  return 1;
}
extern "C" int native_ufs_log_sync (void)
{
  return gLogRegionBlocks && hostSyncCache () == kIOReturnSuccess;
}
static char gRootDiagnosticText[2500];
'''
    return ufs, root_commands


def function_body(source, signature):
    """Return one complete C/C++ function body, including surrounding braces."""
    start = source.index(signature)
    opening = source.index('{', start)
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == '{':
            depth += 1
        elif source[index] == '}':
            depth -= 1
            if depth == 0:
                return source[start:index + 1]
    raise AssertionError(f'Unclosed function: {signature}')


class BootLogPolicyTest(unittest.TestCase):
    @unittest.skipIf(parse_config is None, 'requires the UniXNU base scripts on PYTHONPATH')
    def test_diagnostic_archive_is_force_loaded_once(self):
        source = (ROOT / 'configs/peridot_defconfig').read_text()
        self.assertEqual(source.count('CONFIG_XNU_EXTRA_LD_ARCHIVES='), 1)
        config = parse_config(source)
        self.assertTrue(config['XNU_SOURCE_STORAGE_DIAG'])
        self.assertIn('-Wl,-force_load,{tree}/build/sheng-source-storage/libShengSourceStorage.a',
                      config['XNU_EXTRA_LD_ARCHIVES'])

    def test_source_storage_weakly_imports_the_boot_log_writer(self):
        source = (ROOT / 'package/SourceStorage.cpp').read_text()
        self.assertNotIn('__attribute__((weak)) void boot_log_tick', source)
        self.assertIn('extern "C" void boot_log_tick(unsigned) __attribute__((weak_import));', source)
        self.assertIn('if (&boot_log_tick) boot_log_tick(0);', source)

    def test_reference_link_force_loads_diagnostics_archive_only(self):
        source = (ROOT / 'scripts/build-fileset-release-reference.py').read_text()
        self.assertIn('forced.append(source_storage)', source)
        self.assertNotIn('archives.append(source_storage)', source)
        self.assertIn('forced.append(platform_power)', source)
        self.assertNotIn('archives.append(platform_power)', source)

    def test_writer_starts_before_data_disk_registration(self):
        source = (ROOT / 'package/SourceStorage.cpp').read_text()
        self.assertLess(source.index('boot_log_tick(0);'),
                        source.index('start_data_disk(provider);'))

    def test_log_stall_is_not_fatal_by_default(self):
        source = (ROOT / 'package/SourceStorage.cpp').read_text()
        self.assertIn('sheng-log-panic', source)
        self.assertIn('static bool boot_log_panic_on_stall(void)', source)
        self.assertGreaterEqual(source.count('if (boot_log_panic_on_stall())'), 2)
        self.assertNotIn(
            'if (still >= 20)\n            panic(',
            source,
        )

    def test_lock_wait_sleeps_and_real_command_failures_quarantine(self):
        ufs, root_commands = log_policy_sources()
        transformed_ufs, transformed_root = builder.peridot_bounded_log_io(
            ufs, root_commands)
        self.assertIn('#include "PeridotRootCommands.h"', transformed_ufs)
        self.assertIn('#include "PeridotUfsSnapshot.h"', transformed_ufs)
        self.assertIn('kLogLockWaitUs = 200000', transformed_ufs)
        self.assertEqual(
            transformed_ufs.count('const IOReturn status = hostWrite4k'),
            2,
        )
        self.assertEqual(
            transformed_ufs.count('kLogLockWaitUs, kLogCommandTimeoutUs, true'),
            3,
        )
        self.assertIn(
            'hostSyncCache (kLogLockWaitUs, kLogCommandTimeoutUs, true)',
            transformed_ufs,
        )
        self.assertEqual(
            transformed_ufs.count('peridotUfsIoStatus (status)'), 3)
        self.assertIn('PERIDOT_UFS_IO_OK', transformed_root)
        self.assertIn('PERIDOT_UFS_IO_BUSY', transformed_root)
        self.assertIn('PERIDOT_UFS_IO_ERROR', transformed_root)
        self.assertIn('native_ufs_log_sync_attempts', transformed_ufs)
        self.assertIn('native_ufs_log_sync_failures', transformed_ufs)
        self.assertIn('enum class HostLockResult', transformed_root)
        self.assertIn('IOLockTryLock (gHost.lock)', transformed_root)
        self.assertIn('IOSleep (1);', transformed_root)
        self.assertEqual(transformed_root.count('IODelay (1);'), 1)
        self.assertIn(
            '__atomic_fetch_add (&gHostLockWaitTimeouts, 1U, __ATOMIC_RELAXED);',
            transformed_root,
        )
        self.assertIn(
            'status == kIOReturnBusy && gHost.ready && !gHost.poisoned',
            transformed_root,
        )
        self.assertIn('if (held == HostLockResult::Timeout) return kIOReturnBusy;',
                      transformed_root)
        self.assertIn('HostLockResult::PanicUnlocked', transformed_root)
        self.assertIn('lockWaitUs = 0', transformed_root)
        self.assertIn('static void hostQuarantine (void)', transformed_root)
        self.assertEqual(transformed_root.count('hostQuarantine ();'), 6)
        self.assertEqual(
            transformed_root.count('gHost.poisoned = true;'), 1)
        self.assertIn(
            '__atomic_fetch_add (&gHostCommandFailures, 1U, __ATOMIC_RELAXED);',
            transformed_root,
        )
        self.assertNotIn('gHostDiagnostic', transformed_root)
        self.assertNotIn('gHostDiagnosticFailures', transformed_root)
        quarantine = transformed_root[
            transformed_root.index('static void hostQuarantine (void)'):
            transformed_root.index('struct HardwareTransferPort {')
        ]
        self.assertIn('gHost.poisoned = true;', quarantine)
        self.assertIn('gHost.ready = false;', quarantine)
        self.assertNotIn('return;', quarantine)
        self.assertIn('bool diagnostic = false)', transformed_root)
        self.assertEqual(transformed_root.count('(void)diagnostic;'), 2)
        self.assertNotIn('previousDiagnostic', transformed_root)
        self.assertIn('static struct peridot_ufs_failure gUfsFailure;',
                      transformed_ufs)
        self.assertIn('static void latchUfsFailure (IOReturn result, uint32_t ocs)',
                      transformed_ufs)
        self.assertIn(
            'if (result != kIOReturnSuccess) latchUfsFailure (result, ocs);',
            transformed_ufs,
        )
        self.assertIn('gUfsFailure = next;', transformed_ufs)

    def test_ufs_snapshot_separates_lock_busy_command_failures_and_latched_failure(self):
        ufs, root_commands = log_policy_sources()
        transformed_ufs, _ = builder.peridot_bounded_log_io(
            ufs, root_commands)
        snapshot = transformed_ufs[
            transformed_ufs.index('// Passive software snapshot for BootLog:'):
            transformed_ufs.index('static char gRootDiagnosticText[2500];')
        ]
        for field in (
            'gHost.ready',
            'gHost.poisoned',
            'IOLockTryLock (gHost.lock)',
            'gRootDiagnostic',
            'd.lba',
            'd.command',
            'd.type',
            'd.opcode',
            'd.ocs',
            'd.result',
            'd.polls',
            'd.doorbell',
            'd.interrupt',
            'd.failures',
            'out->lock_busy = out->lock_state == 2 ? 1U : 0U;',
            'out->lock_wait_timeouts = __atomic_load_n (&gHostLockWaitTimeouts',
            'out->command_failures = __atomic_load_n (&gHostCommandFailures',
            'out->last_failure = gUfsFailure;',
        ):
            self.assertIn(field, snapshot)
        self.assertNotIn('IOLockLock (', snapshot)
        self.assertNotIn('read32 (', snapshot)
        self.assertNotIn('hostScsiDir (', snapshot)

        source = (ROOT / 'package/BootLog.c').read_text()
        self.assertIn('#include "PeridotUfsSnapshot.h"', source)
        self.assertIn('compose_ufs_runtime(', source)
        self.assertIn('"[ufs runtime]"', source)
        self.assertIn('!strncmp(text + in, "[ufs runtime]", 13)', source)
        self.assertIn('at = compose_ufs_runtime(out, at, cap);', source)
        for field in (
            'lock_busy=%u',
            'lock_wait_timeouts=%u command_failures=%u',
            'UF last_failure valid=%u category=%u ready=%u poisoned=%u',
            'UF last_failure lba=%llx command=%u type=%x opcode=%x lun=%u',
            'UF last_failure list=%llx far=%llx polls=%u',
            'UF last_failure hcs=%x hce=%x run_stop=%x ahit=%x',
        ):
            self.assertIn(field, source)

    def test_post_lock_quarantine_checks_release_the_lock_before_touching_dma(self):
        ufs, root_commands = log_policy_sources()
        _, transformed = builder.peridot_bounded_log_io(ufs, root_commands)
        guard = '''  if (!gHost.ready || gHost.poisoned) {
    hostUnlock (held);
    return kIOReturnNotReady;
  }'''

        write = function_body(
            transformed,
            'static IOReturn hostWrite4k (uint8_t lun, uint64_t lba, '
            'uint32_t blocks, const void *src, bool fua = false,',
        )
        lock = write.index('const HostLockResult held = hostLock (lockWaitUs);')
        timeout = write.index(
            'if (held == HostLockResult::Timeout) return kIOReturnBusy;',
            lock,
        )
        recheck = write.index(guard, timeout)
        diagnostic = write.index('gRootDiagnostic.lba = lba;', recheck)
        dma_copy = write.index(
            'memcpy (gHost.virt + kDataOffset, src, blocks * 4096U);',
            recheck,
        )
        command = write.index('hostScsiDir (', dma_copy)
        final_unlock = write.rindex('hostUnlock (held);')
        self.assertLess(timeout, recheck)
        self.assertLess(recheck, diagnostic)
        self.assertLess(recheck, dma_copy)
        self.assertLess(dma_copy, command)
        self.assertLess(command, final_unlock)
        self.assertEqual(write.count('hostUnlock (held);'), 2)
        self.assertNotIn('hostQuarantine', write)
        self.assertEqual(write.count(guard), 1)

        sync = function_body(
            transformed,
            'static IOReturn hostSyncCache (uint32_t lockWaitUs = 0, '
            'uint32_t commandTimeoutUs = 10000000,',
        )
        lock = sync.index('const HostLockResult held = hostLock (lockWaitUs);')
        timeout = sync.index(
            'if (held == HostLockResult::Timeout) return kIOReturnBusy;',
            lock,
        )
        recheck = sync.index(guard, timeout)
        cdb = sync.index('uint8_t cdb[10] = { 0x35 };', recheck)
        request = sync.index('hostScsiDir (', cdb)
        final_unlock = sync.rindex('hostUnlock (held);')
        self.assertLess(timeout, recheck)
        self.assertLess(recheck, cdb)
        self.assertLess(cdb, request)
        self.assertLess(request, final_unlock)
        self.assertEqual(sync.count('hostUnlock (held);'), 2)
        self.assertNotIn('hostQuarantine', sync)
        self.assertEqual(sync.count(guard), 1)

        helper = function_body(
            transformed,
            'static void hostUnlock (HostLockResult held)',
        )
        self.assertIn(
            'if (held == HostLockResult::Acquired) IOLockUnlock (gHost.lock);',
            helper,
        )
        self.assertNotIn('IOLockUnlock', write)
        self.assertNotIn('IOLockUnlock', sync)

    def test_quarantine_recheck_is_final_and_only_safe_lock_timeout_retries(self):
        ufs, root_commands = log_policy_sources()
        _, transformed = builder.peridot_bounded_log_io(ufs, root_commands)
        mapping = function_body(
            transformed,
            'static int peridotUfsIoStatus (IOReturn status)',
        )
        self.assertLess(
            mapping.index('if (status == kIOReturnSuccess) return PERIDOT_UFS_IO_OK;'),
            mapping.index(
                'if (status == kIOReturnBusy && gHost.ready && !gHost.poisoned) '
                'return PERIDOT_UFS_IO_BUSY;'
            ),
        )
        self.assertLess(
            mapping.index('PERIDOT_UFS_IO_BUSY;'),
            mapping.index('return PERIDOT_UFS_IO_ERROR;'),
        )
        self.assertNotIn('PERIDOT_UFS_IO_BUSY', mapping[mapping.index(
            'return PERIDOT_UFS_IO_ERROR;'):])

        quarantine = function_body(
            transformed,
            'static void hostQuarantine (void)',
        )
        self.assertIn(
            '__atomic_fetch_add (&gHostCommandFailures, 1U, __ATOMIC_RELAXED);',
            quarantine,
        )
        self.assertIn('gHost.poisoned = true;', quarantine)
        self.assertIn('gHost.ready = false;', quarantine)

    def test_main_thread_kernel_stack_and_state_are_saved_and_exported(self):
        details = (ROOT / 'package/BootUiTraceDetails.h').read_text()
        self.assertIn('uint64_t kernel[BT_KFRAMES];', details)
        self.assertIn('unsigned state,hint;', details)
        self.assertIn('int pri;', details)
        self.assertIn('uint64_t event;', details)
        probe = (ROOT / 'package/BootUiTraceProbe.c').read_text()
        self.assertIn(
            'memcpy(main->kernel,sample_k[i],sizeof(main->kernel));'
            'main->state=sample_state[i];main->hint=sample_hint[i];',
            probe,
        )
        self.assertIn('main->pri=sample_pri[i];main->event=sample_event[i];',
                      probe)
        self.assertIn('"STK%c K st=%x hint=%u pri=%d ev=%llx"', probe)
        self.assertIn('"STK%c K%02u"', probe)

    def test_short_lived_roles_retain_their_last_complete_main_sample(self):
        probe = (ROOT / 'package/BootUiTraceProbe.c').read_text()
        details = (ROOT / 'package/BootUiTraceDetails.h').read_text()
        self.assertIn('unsigned last_observed;', details)
        self.assertIn('m->last_observed?" last=1":""', details)
        self.assertIn(
            'static void bt_main_rows(const struct bt_main *main,unsigned roles,',
            details,
        )
        main_rows = function_body(
            details,
            'static void bt_main_rows(const struct bt_main *main,unsigned roles,',
        )
        self.assertLess(
            main_rows.index('if(role>=roles)continue;'),
            main_rows.index('const struct bt_main *m=&main[role]'),
        )
        self.assertIn(
            'bt_main_rows(published_main,BT_ROLES,(page-groups_pages)*2,',
            probe,
        )
        publish = function_body(
            probe,
            'void boot_ui_trace_publish(void)',
        )
        fresh = publish.index('if(draft_main[role].pid)')
        update = publish.index('draft_main[role].last_observed=0;*main=draft_main[role];', fresh)
        retained = publish.index('else if(main->pid)')
        mark = publish.index('main->last_observed=1;', retained)
        self.assertLess(fresh, update)
        self.assertLess(update, retained)
        self.assertLess(retained, mark)
        self.assertNotIn('memcpy(published_main,draft_main', publish)
        self.assertIn('!m->last_observed', probe)
        self.assertIn('m->last_observed?" last=1":""', probe)

    def test_phase_and_round_publication_order(self):
        source = (ROOT / 'package/BootLog.c').read_text()
        writer = source[source.index('static void writer('):
                        source.index('void boot_log_panic_flush')]
        for phase in (
            'LogPhaseCompose',
            'LogPhaseSlotWrite',
            'LogPhaseMsgCopy',
            'LogPhaseMsgWrite',
            'LogPhaseHeaderWrite',
            'LogPhaseSync',
            'LogPhaseSleep',
        ):
            self.assertIn(f'boot_log_phase_set({phase}', source)
        header = writer.index('io_status = native_ufs_log_write(0, 1, boot_log_buffer);')
        sync = writer.index(
            'io_status = &native_ufs_log_sync ? native_ufs_log_sync() : PERIDOT_UFS_IO_ERROR;',
            header,
        )
        publish = writer.index('h = next;', sync)
        rounds = writer.index('boot_log_rounds = next_round;', publish)
        self.assertLess(header, sync)
        self.assertLess(sync, publish)
        self.assertLess(publish, rounds)
        self.assertIn('struct boot_log_header next = h;', writer)
        self.assertIn('memcpy(boot_log_buffer, &next, sizeof next);', writer)
        self.assertIn('if (io_status == PERIDOT_UFS_IO_OK && log_sync)', writer)
        self.assertNotIn('h.rounds = boot_log_rounds;', writer)
        phase = source.index('static void boot_log_phase_set(')
        phase_end = source.index('\n}', phase)
        phase_body = source[phase:phase_end]
        self.assertNotIn('native_ufs_log_write', phase_body)
        self.assertNotIn('native_ufs_log_sync', phase_body)
        self.assertIn(
            'next.phase = boot_log_phase; next.phase_round = boot_log_phase_round;',
            writer,
        )
        self.assertIn(
            'next.phase_uptime = boot_log_phase_uptime; next.phase_errors = boot_log_phase_errors;',
            writer,
        )

    def test_lock_busy_retries_same_round_without_touching_committed_header(self):
        source = (ROOT / 'package/BootLog.c').read_text()
        writer = source[source.index('static void writer('):
                        source.index('void boot_log_panic_flush')]
        self.assertIn('LogBusyRetryMs = 100', source)
        self.assertEqual(
            writer.count('if (io_status == PERIDOT_UFS_IO_BUSY)'), 2)
        self.assertEqual(writer.count('IOSleep(LogBusyRetryMs);'), 2)
        self.assertEqual(writer.count('h = next;'), 1)
        self.assertIn(
            'native_ufs_log_write(LogSlotFirst + '
            '(uint64_t)(h.slots_written % slot_count) * LogSlotBlocks',
            writer,
        )
        self.assertNotIn('next.slots_written % slot_count', writer)
        self.assertIn('++next.slots_written;', writer)
        self.assertNotIn('content_ok &=', writer)
        self.assertEqual(writer.count('++h.write_errors;'), 2)
        self.assertEqual(writer.count('boot_log_errors = ++errors;'), 2)
        cursor = 0
        for _ in range(2):
            start = writer.index('if (io_status == PERIDOT_UFS_IO_BUSY)', cursor)
            end = writer.index('}', start)
            block = writer[start:end + 1]
            self.assertIn('IOSleep(LogBusyRetryMs);', block)
            self.assertIn('continue;', block)
            for forbidden in (
                'write_errors',
                'boot_log_rounds',
                'boot_log_errors',
                'h = next',
                'native_ufs_log_write',
            ):
                self.assertNotIn(forbidden, block)
            cursor = end + 1
        self.assertIn('static int log_export_status(int status)', source)
        self.assertIn('return status == PERIDOT_UFS_IO_BUSY ? -12 : -6;', source)
        self.assertNotIn('!native_ufs_export_write', source)

    def test_per_round_sync_is_opt_in_and_default_off(self):
        source = (ROOT / 'package/BootLog.c').read_text()
        self.assertIn('PE_parse_boot_argn("sheng-log-sync", &log_sync, sizeof log_sync);', source)
        self.assertIn('log_sync = log_sync == 1;', source)
        self.assertIn('if (io_status == PERIDOT_UFS_IO_OK && log_sync)', source)
        self.assertIn(
            'io_status = &native_ufs_log_sync ? native_ufs_log_sync() : PERIDOT_UFS_IO_ERROR;',
            source,
        )
        self.assertIn('boot_log_sync_enabled = log_sync;', source)
        entry = (ROOT / 'scripts/build-peridot-entry.py').read_text()
        self.assertIn("'--sheng-log-sync', action='store_true'", entry)
        self.assertIn("f'sheng-log-sync={int(args.sheng_log_sync)}'", entry)
        self.assertIn('sheng_log_sync=args.sheng_log_sync', entry)

    def test_fast_ring_only_export_freezes_slot_and_retries_boundedly(self):
        source = (ROOT / 'package/BootLog.c').read_text()
        ring = source[source.index('enum {DiagRingAttempts'):
                      source.index('static void diag_thread')]
        for forbidden in (
            'boot_diag_scan',
            'boot_diag_stream',
            'rings_build',
            'boot_process_snapshot',
            'vnode_',
            'vn_rdwr',
        ):
            self.assertNotIn(forbidden, ring)
        for expected in (
            'DiagRingAttempts = 3',
            'SHEXR001',
            'M2VCACH1',
            'kernel.rings.txt',
            'boot_diag_snapshot',
            'diag_flush(&k)',
            'IOSleep(DiagRingRetryMs)',
        ):
            self.assertIn(expected, ring)
        self.assertIn('__atomic_store_n(&boot_diag_snapshot_bytes, frozen, __ATOMIC_RELEASE);', source)
        self.assertIn('memcpy(boot_diag_snapshot, boot_log_buffer, cap);', source)
        self.assertIn('boot_diag_mode = diag_full ? "full-vfs" : "ring-only";', source)
        self.assertIn(': kernel_thread_start_priority(ring_diag_thread, NULL, MINPRI_KERNEL, &diag);', source)
        self.assertIn('boot_diag_attempts = attempt;', ring)

    def test_diagnostic_export_defaults_to_65_ring_only_with_explicit_full_mode(self):
        source = (ROOT / 'package/BootLog.c').read_text()
        self.assertIn('diag_at = 65;', source)
        self.assertIn('sheng-diag-export', source)
        self.assertIn('sheng-diag-full', source)
        self.assertIn('0 disables export', source)
        entry = (ROOT / 'scripts/build-peridot-entry.py').read_text()
        self.assertIn("'--sheng-diag-export', type=int, default=65", entry)
        self.assertIn("'--sheng-diag-full', action='store_true'", entry)
        self.assertIn("f'sheng-diag-export={args.sheng_diag_export}'", entry)
        self.assertIn("'sheng-diag-full=1'", entry)
        self.assertIn('sheng_diag_export_seconds=args.sheng_diag_export', entry)
        self.assertIn("sheng_diag_mode='full-vfs' if args.sheng_diag_full else 'ring-only'", entry)
        self.assertIn('sheng_diag_full=args.sheng_diag_full', entry)
        timed = (ROOT / 'scripts/peridot-timed-test.py').read_text()
        self.assertIn('diag_mode = "full-vfs" if diag_full else "ring-only"', timed)
        self.assertIn('f"log-sys=1 sheng-diag-export={diag_export}"', timed)
        self.assertIn('j.get("sheng_diag_export_seconds") == diag_export', timed)
        self.assertIn('j.get("sheng_diag_mode") == diag_mode', timed)

    def test_diagnostic_scene_shots_can_be_disabled_without_stopping_ipc_trace(self):
        source = (ROOT / 'package/BootDiagExport.c').read_text()
        tick = source[source.index('void boot_diag_shot_tick(unsigned now) {'):]
        tick = tick[:tick.index('\n}') + 2]
        self.assertIn(
            'unsigned shots = 1;\n'
            '  PE_parse_boot_argn("sheng-diag-shots", &shots, sizeof shots);\n'
            '  if (!shots) return;',
            tick,
        )
        self.assertLess(tick.index('ipc_trace_tick();'), tick.index('if (!shots) return;'))
        self.assertLess(tick.index('if (!shots) return;'), tick.index('IOMallocAligned'))
        board = (ROOT / 'board.toml').read_text()
        self.assertIn('"sheng-diag-shots=0",', board)
        timed = (ROOT / 'scripts/peridot-timed-test.py').read_text()
        self.assertIn('sheng-diag-shots=0', timed)

    def test_device_package_precedes_stale_core_tree_copy(self):
        source = (ROOT / 'scripts/build-sheng-source-storage.py').read_text()
        self.assertIn(
            "    if device != tree:\n"
            "        package_dirs = [device / 'package', device / 'kits/peridot', "
            "tree / 'kits/peridot', tree / 'package']\n"
            "    else:\n"
            "        package_dirs = [tree / 'kits/peridot', tree / 'package']\n",
            source,
        )

    def test_disabled_log_groups_skip_expensive_probes(self):
        source = (ROOT / 'package/BootLog.c').read_text()
        expected = (
            'log_group_enabled(LogDisplay) && &native_legacy_properties_now',
            'log_group_enabled(LogDisplay) && &native_legacy_state_words',
            'log_group_enabled(LogGpu) && &native_adreno_metal_rows',
            'log_group_enabled(LogInput) && &native_hid_input_registry',
            'log_group_enabled(LogWifi) && &native_wifi_stats',
            'log_group_enabled(LogAudio) && &native_audio_stats',
            'log_group_enabled(LogPower) && &native_battery_stats',
        )
        for condition in expected:
            self.assertIn(condition, source)

    def test_watchdog_snapshot_uses_vinfo_and_is_published_in_slot_and_header(self):
        source = (ROOT / 'package/BootLog.c').read_text()
        header = (ROOT / 'package/PeridotUfsSnapshot.h').read_text()
        for field in (
            'uint32_t event_word;',
            'uint32_t commit_word;',
            'uint32_t shown_word;',
            'uint32_t reset_reason;',
            'uint32_t heartbeat;',
            'uint32_t last_grid;',
        ):
            self.assertIn(field, header)
        for expected in (
            'extern struct boot_log_progress_vinfo vinfo __attribute__((weak_import));',
            'if (!&vinfo) return;',
            'const volatile struct boot_log_progress_vinfo *v = &vinfo;',
            'height != 2712 || width != 1220 || depth != 32 || stride != 4880',
            'base + (uint64_t)1344 * 4880',
            'event_before = g[-1], commit_before = g[-2]',
            'event_after = g[-1], commit_after = g[-2]',
            'stable = event_before == event_after && commit_before == commit_after',
            'PERIDOT_WATCHDOG_PRESENT | (stable ? PERIDOT_WATCHDOG_STABLE : 0)',
            'compose_watchdog(out, at, cap, watchdog);',
            '!strncmp(text + in, "[watchdog]", 11)',
            'struct peridot_watchdog_snapshot watchdog;',
            'sample_peridot_watchdog(&watchdog);',
            'next.watchdog = watchdog;',
            '__builtin_offsetof(struct boot_log_header, watchdog) == 164',
            'sizeof(struct boot_log_header) == 192',
        ):
            self.assertIn(expected, source)
        self.assertNotIn('boot_progress_panic_vinfo', source)
        snapshot = source[
            source.index('static void sample_peridot_watchdog('):
            source.index('static size_t compose_watchdog(')
        ]
        self.assertNotIn('IOLock', snapshot)
        self.assertNotIn('IOSleep', snapshot)
        self.assertNotIn('native_ufs_log_write', snapshot)
        writer = source[
            source.index('static void writer('):
            source.index('void boot_log_panic_flush')
        ]
        self.assertEqual(writer.count('native_ufs_log_write('), 3)
        self.assertEqual(writer.count('sample_peridot_watchdog(&watchdog);'), 1)
        self.assertIn('next.watchdog = watchdog;', writer)

    def test_trace_report_decodes_slot_and_header_watchdog_stages(self):
        text = """\
#slot 36 t=72s tag=
[watchdog]
WD flags=3 event=0xd500000c commit=0xd500000c shown=0xd5000004 reset=0x00000000 heartbeat=0x0000004c last=0x00000000
"""
        entry = {
            'grid_events': {
                '0': 'init_exec_zero',
                '1': '_shared_region_check_np_before_vm_shared_region_start_address',
                '2': '_shared_region_check_np_before_vm_shared_region_update_task',
            }
        }
        report = trace_report.parse_trace_text(text, entry)
        watchdog = report['watchdog']
        self.assertTrue(watchdog['present'])
        self.assertTrue(watchdog['stable'])
        self.assertEqual(watchdog['event_word'], 0xD500000C)
        self.assertEqual(watchdog['commit_word'], 0xD500000C)
        self.assertEqual(
            watchdog['commit_checkpoints'],
            [
                'init_exec_zero',
                '_shared_region_check_np_before_vm_shared_region_start_address',
            ],
        )
        self.assertEqual(
            watchdog['commit_highest_checkpoint'],
            '_shared_region_check_np_before_vm_shared_region_start_address',
        )
        self.assertEqual(
            watchdog['shown_highest_checkpoint'], 'init_exec_zero'
        )
        self.assertTrue(watchdog['heartbeat_matches_commit'])
        self.assertFalse(watchdog['shown_matches_commit'])
        summary = trace_report.format_report(report)
        self.assertIn('watchdog [source=slot slot=36 time=72s]', summary)
        self.assertIn('present=1 stable=1', summary)
        self.assertIn(
            'highest=_shared_region_check_np_before_vm_shared_region_start_address',
            summary,
        )

        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / 'capture'
            run = capture / 'persistent' / 'run'
            run.mkdir(parents=True)
            (capture / 'entry.json').write_text(json.dumps(entry))
            (run / 'slots.txt').write_text('#slot 37 t=74s tag=\n')
            blob = bytearray(4096)
            struct.pack_into('<8sII', blob, 0, b'SHLOG001', 4, 192)
            struct.pack_into('<I', blob, 64, 74)
            struct.pack_into('<I', blob, 68, 38)
            struct.pack_into('<I', blob, 84, 2)
            struct.pack_into(
                '<7I',
                blob,
                164,
                3,
                0xD5000008,
                0xD5000008,
                0xD5000004,
                0xA11D0001,
                0x4C,
                0xD5000008,
            )
            (run / 'log.bin').write_bytes(blob)
            parsed = trace_report.parse_report(run / 'slots.txt')
            header_watchdog = parsed['watchdog_header']
            self.assertEqual(header_watchdog['source'], 'header')
            self.assertEqual(header_watchdog['round'], 38)
            self.assertEqual(header_watchdog['uptime_s'], 74)
            self.assertEqual(header_watchdog['writer_state'], 2)
            self.assertEqual(header_watchdog['reset_reason_name'], 'idle')
            self.assertEqual(
                header_watchdog['last_grid_highest_checkpoint'],
                '_shared_region_check_np_before_vm_shared_region_start_address',
            )
            summary = trace_report.format_report(parsed)
            self.assertIn(
                'watchdog [source=header round=38 uptime=74s writer_state=2]',
                summary,
            )
            self.assertIn('reset=0xa11d0001(idle)', summary)


if __name__ == '__main__':
    unittest.main()
