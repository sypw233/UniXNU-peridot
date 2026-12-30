#!/usr/bin/env python3
"""Build the arm64e source UFS runtime and its authenticated policy handoff.

The original IOStorageFamily and APFS stay in the kernel collection. Only the
public IOBlockStorageDevice implementation is compiled here; its metaclass is
registered late below the original class so the original storage driver can
match the source-backed device. Binary interface qualification is separate.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def peridot_policy_reader(source):
    # The installed SHNGROOT v2 objects contain the entire signed envelope.
    # Retain support for upstream table-only objects and the final vr_open.
    start = source.index('static bool readPolicyTable (')
    end = source.index('// Time spent hashing', start)
    call = 'readPolicyTable (label, reinterpret_cast<uint8_t *> (verifiedStorage)'
    if source.count(call) != 1:
        raise ValueError('Unexpected NativeUfs policy reader')
    source = source[:start] + '''#include "peridot_policy.h"
static bool readPolicyTable (const char *window, const uint8_t *manifest, uint8_t *table, uint64_t tableBytes)
{
  char name[32];
  if (snprintf(name, sizeof(name), "%s.vroot", window) >= static_cast<int>(sizeof(name))) return false;
  for (unsigned i = 0; i < gRootObjects; ++i) {
    const auto &object = gRootObject[i];
    if (strcmp(object.name, name)) continue;
    if (object.offset > UINT64_MAX - gRootObjectBase) return false;
    return peridotReadPolicy(gRootObjectBase + object.offset, object.size, manifest, table, tableBytes,
      gScratch, [](uint64_t lba, uint32_t blocks, uint8_t *dst) {
        return hostRead4k(0, lba, blocks, dst) == kIOReturnSuccess;
      });
  }
  return false;
}
''' + source[end:]
    source = source.replace(call, call.replace('label,', 'label, manifest,'))
    # ShengUfs d9cdb02c+ caches header-only policy tables in VerifiedTableCache.h,
    # assuming table-only .vroot objects whose size equals the hash table. The
    # installed SHNGROOT v2 objects prepend the signed envelope (header+signature),
    # so keep the envelope-aware peridotReadPolicy path above (it handles both).
    cache_call = '    if (vrootCacheWanted ()) return configureCachedTable (manifest, hashBytes);'
    if source.count(cache_call) != 1:
        raise ValueError('Unexpected NativeUfs policy cache')
    source = source.replace(cache_call, '    (void) vrootCacheWanted ();')
    return source


def peridot_media_diagnostics(source, windows=2):
    # The camera sees the panic return address, not the formatted message.
    # Preserve normal cleanup and report only after startRoot has returned.
    site = '      panic ("NATIVE_UFS media report: root start failed (blocks=%u)", native_ufs_blocks_published);'
    if source.count(site) != 1:
        raise ValueError('Unexpected probe 12 failure path')
    # Observe the publisher's own result, including the final UUID/ancestor wait.
    publisher = 'static void publishThread (void *, wait_result_t)\n{'
    publish = '  UfsRootPublicationResult result = ufsPublishRootWindows (operations, gPublicationPlan);'
    if source.count(publisher) != 1 or source.count(publish) != 1:
        raise ValueError('Unexpected UFS publication path')
    source = source.replace(publisher, 'static unsigned peridotPairReady;\n' + publisher)
    source = source.replace(publish, publish + f'''
  if (result.phase == UfsRootPhase::Complete && result.published == {windows} && gPublicationPlan.count == {windows})
    __atomic_store_n (&peridotPairReady, 1U, __ATOMIC_RELEASE);''')
    start = source.index('static void mediaReportThread (void *, wait_result_t)\n{')
    end = source.index('bool NativeUfs::start (', start)
    report = source[start:end]
    deadline = 'tick < 200; tick++) {      // up to 20 s'
    finish = '  panic ("%s", gMediaReport);'
    if report.count(deadline) != 1 or report.count(finish) != 1 or report.count('if (count >= 4)') != 1:
        raise ValueError('Unexpected media report loop')
    report = report.replace('if (count >= 4)', 'if (__atomic_load_n (&peridotPairReady, __ATOMIC_ACQUIRE))')
    report = report.replace(deadline, 'tick < 60; tick++) {      // 6 s within CPU1 timer')
    report = report.replace(finish, '''  if (native_ufs_block_failures) panic ("PERIDOT_MEDIA_READ_ERROR");
  if (!native_ufs_blocks_published) panic ("PERIDOT_MEDIA_NO_DEVICE");
  if (!native_ufs_block_reads) panic ("PERIDOT_MEDIA_NO_READ");
  if (native_ufs_blocks_published == 1) panic ("PERIDOT_MEDIA_ONE_DEVICE");
  if (__atomic_load_n (&peridotPairReady, __ATOMIC_ACQUIRE)) {
    unsigned check = 0;
    if (!PE_parse_boot_argn("peridot-pmgr-check", &check, sizeof(check)) || check != 1)
      panic ("PERIDOT_MEDIA_BOTH_UUID_READY");
    if (OSKextLoadKextWithIdentifier("com.apple.driver.ApplePMGR") != 0)
      panic ("PERIDOT_PMGR_LOAD_ERROR");
    const auto *base = peridotLookupClass("ApplePMGRBase");
    const auto *provider = peridotLookupClass("ApplePMGR");
    const auto *nub = peridotLookupClass("ApplePMGRNub");
    const auto *parent = peridotLookupClass("IOPMGR");
    if (!base || !provider || !nub || !parent) panic ("PERIDOT_PMGR_CLASS_MISSING");
    if (base->getClassSize() != 0x88 || provider->getClassSize() != 0x738d8 || nub->getClassSize() != 0x740)
      panic ("PERIDOT_PMGR_SIZE_MISMATCH");
    if (base->getSuperClass() != parent || provider->getSuperClass() != base || nub->getSuperClass() != &IOService::gMetaClass)
      panic ("PERIDOT_PMGR_PARENT_MISMATCH");
    if (PE_parse_boot_argn("peridot-data-check", &check, sizeof(check)) && check == 1) {
      char path[64];
      dev_t device;
      for (unsigned tick = 0; tick < 50; ++tick) {
        if (native_ram_block_volume_device(PERIDOT_DATA_UUID, &device, path, sizeof(path))) {
          if (native_data_persist_state) panic ("PERIDOT_DATA_STORE_ACTIVE");
          panic ("PERIDOT_DATA_UUID_READY");
        }
        IOSleep(100);
      }
      if (!native_ram_block_ready) panic ("PERIDOT_DATA_DISK_MISSING");
      if (!native_ram_block_reads) panic ("PERIDOT_DATA_NO_READ");
      if (native_ram_block_failures) panic ("PERIDOT_DATA_IO_ERROR");
      panic ("PERIDOT_DATA_UUID_TIMEOUT");
    }
    panic ("PERIDOT_PMGR_CLASSES_READY");
  }
  if (count < 4) panic ("PERIDOT_MEDIA_TWO_DEVICES");
  panic ("PERIDOT_MEDIA_FOUR_OR_MORE");''')
    report = '''#include <libkern/c++/OSSymbol.h>
#include <libkern/OSKextLib.h>
extern "C" int native_ram_block_volume_device(const char *, dev_t *, char *, size_t);
extern "C" volatile uint32_t native_ram_block_ready, native_data_persist_state;
extern "C" volatile uint64_t native_ram_block_reads, native_ram_block_failures;
static const OSMetaClass *peridotLookupClass(const char *name)
{
  const OSSymbol *key = OSSymbol::withCString(name);
  if (!key) return nullptr;
  const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(key);
  key->release();
  return meta;
}
''' + report
    source = source[:start] + report + source[end:]
    checks = []
    for reason in ('root manifest rejected', 'root windows require distinct OS and SystemOS',
                   'root IOService start failed'):
        checks.append(('native_ufs_root_failure && !strcmp(native_ufs_root_failure, "%s")' % reason, reason))
    for step in (1, 2):
        checks.append((f'native_ufs_root_step == {step}', f'step {step}'))
    for status in ('VR_FORMAT', 'VR_KEY', 'VR_SIGNATURE', 'VR_HASH_TABLE', 'VR_BLOCK'):
        checks.append((f'gRootDiagnostic.stage && !strcmp(gRootDiagnostic.stage, "owner signature and hash table") && gRootDiagnostic.verify == {status}', status))
    for stage in ('policy count invalid', 'policy envelope invalid', 'duplicate capacity-matching policy',
                  'no capacity-matching policy', 'policy header block count', 'policy size overflow',
                  'policy allocation', 'policy table object read', 'policy read-only protection',
                  'owner signature and hash table', 'root window allocation/configuration',
                  'root window attachment', 'signed window identities', 'root publisher thread'):
        checks.append((f'gRootDiagnostic.stage && !strcmp(gRootDiagnostic.stage, "{stage}")', stage))
    lines = ['#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK']
    for condition, label in checks:
        lines += [f'      if ({condition}) {{',
                  f'        if (gRootDiagnostic.publicationWindow == 1) panic ("PERIDOT_W1 {label}");',
                  f'        panic ("PERIDOT_W0 {label}");', '      }']
    return source.replace(site, '\n'.join(lines + ['#endif', site]))


def peridot_layout(source):
    """Keep the upstream GPT and manifest checks, select a dedicated root."""
    signature = 'static bool findRootLayout (RootLayout *layout, const char **why)'
    label = '  static const char wanted[] = "userdata";'
    if source.count(signature) != 1 or source.count(label) != 1:
        raise ValueError('Unexpected ShengUfs root layout parser')
    source = source.replace(signature, 'template <size_t N>\nstatic bool peridotFindLayout '
                            '(RootLayout *layout, const char **why, const char (&wanted)[N])')
    source = source.replace(label, '').replace('duplicate userdata partition', 'duplicate selected partition')
    source = source.replace('no userdata partition', 'selected partition absent')
    return source + '\n' + signature + '\n{\n  return peridotFindLayout(layout, why, "unixnu");\n}\n'


def peridot_bounded_log_io(ufs, root_commands):
    """Isolate diagnostic log/export I/O from the foreground APFS transport.

    APFS and BootLog share the root transport's UMA/UTRD buffer and host lock.
    Diagnostic commands get a finite lock/command wait.  A bounded lock wait
    sleeps instead of busy-spinning, and a timeout before command submission
    returns BUSY so BootLog can retry the same round.  Once a command may have
    reached the controller, every timeout/fatal/busy/protocol failure retains
    the original quarantine rules and increments command_failures.  Foreground
    APFS and Data-store commands retain their original blocking semantics.
    Lock waiters recheck quarantine after acquiring the lock and before
    touching DMA or preparing a command.  Panic writes retain the historical
    try-then-unlocked path.
    """
    def once(text, old, new, label):
        if text.count(old) != 1:
            raise ValueError(f'Unexpected ShengUfs {label} implementation')
        return text.replace(old, new, 1)

    marker = '// Set once by the panic path'
    if root_commands.count(marker) != 1:
        raise ValueError('Unexpected ShengUfs host lock implementation')
    head = root_commands[:root_commands.index(marker)]
    tail = root_commands[root_commands.index(marker):]
    forward_poison = re.compile(
        r'(?m)^(?P<indent>[ \t]*)gHost\.poisoned = true;\n'
        r'[ \t]*gHost\.ready = false;$')
    reverse_poison = re.compile(
        r'(?m)^(?P<indent>[ \t]*)gHost\.ready = false;\n'
        r'[ \t]*gHost\.poisoned = true;$')
    head, forward_count = forward_poison.subn(
        lambda match: match.group('indent') + 'hostQuarantine ();', head)
    head, reverse_count = reverse_poison.subn(
        lambda match: match.group('indent') + 'hostQuarantine ();', head)
    if forward_count + reverse_count != 6:
        raise ValueError(
            f'Unexpected ShengUfs quarantine sites: {forward_count + reverse_count}')
    transfer = 'struct HardwareTransferPort {'
    head = once(head, transfer, '''static volatile uint32_t gHostLockWaitTimeouts = 0;
static volatile uint32_t gHostCommandFailures = 0;

// Every real transport failure quarantines the shared UMA/UTRD buffer.  There
// is deliberately no diagnostic bypass: a command that timed out, reported a
// fatal/busy state or violated the UPIU protocol may still own DMA memory.
static void hostQuarantine (void)
{
  __atomic_fetch_add (&gHostCommandFailures, 1U, __ATOMIC_RELAXED);
  gHost.poisoned = true;
  gHost.ready = false;
}

''' + transfer, 'host quarantine helper')
    # ShengUfs d9cdb02c+ uses a multi-slot command pool with streaming PRDTs.
    # Preserve the entire upstream slot pool and zero-copy read/write paths,
    # adding only a bounded slot-wait helper and optional timeout parameters
    # for diagnostic BootLog / export callers.
    slot_give = 'static void hostSlotGive (const UfsSlot &slot, bool pooled)\n{'
    tail = once(tail, slot_give, '''enum class HostLockResult : uint8_t { Acquired, PanicUnlocked, Timeout };

static HostLockResult hostSlotTakeWait (uint32_t waitUs, UfsSlot *out, bool *pooled)
{
  *pooled = false;
  if (!waitUs || gHostPanic) {
    *out = hostSlotTake (pooled);
    return gHostPanic ? HostLockResult::PanicUnlocked : HostLockResult::Acquired;
  }
  const uint32_t sleeps = waitUs >= 1000000 ? 1000 : (waitUs + 999) / 1000;
  for (uint32_t waited = 0; waited < sleeps; waited++) {
    if (IOLockTryLock (gSlotLock)) {
      if (gSlotFree) {
        const unsigned index = static_cast<unsigned> (__builtin_ctz (gSlotFree));
        gSlotFree &= ~(1U << index);
        const uint32_t busyNow = __atomic_add_fetch (&gSlotsBusy, 1, __ATOMIC_RELAXED);
        if (busyNow > gSlotsPeak) gSlotsPeak = busyNow;
        IOLockUnlock (gSlotLock);
        *pooled = true;
        *out = ufsSlot (index);
        return HostLockResult::Acquired;
      }
      IOLockUnlock (gSlotLock);
    }
    IOSleep (1);
  }
  __atomic_fetch_add (&gHostLockWaitTimeouts, 1U, __ATOMIC_RELAXED);
  return HostLockResult::Timeout;
}

''' + slot_give, 'bounded slot wait helper')
    tail = once(
        tail,
        'static IOReturn hostWrite4k (uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua = false)',
        'static IOReturn hostWrite4k (uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua = false,\n'
        '                             uint32_t lockWaitUs = 0, uint32_t commandTimeoutUs = 15000000,\n'
        '                             bool diagnostic = false)',
        'hostWrite4k signature')
    tail = once(
        tail,
        '''  if (!gHost.ready || !src || !blocks || blocks > kXferMax / 4096 || lun != 0 || !hostInWindow (lba, blocks)) {
    return kIOReturnBadArgument;
  }''',
        '''  (void)diagnostic;
  if (!gHost.ready || !src || !blocks || blocks > kXferMax / 4096 || lun != 0 || !hostInWindow (lba, blocks) ||
      !commandTimeoutUs) {
    return kIOReturnBadArgument;
  }''',
        'hostWrite4k validation')
    tail = once(
        tail,
        '''    const uint64_t curLba = lba + done;
    bool pooled;
    const UfsSlot slot = hostSlotTake (&pooled);
    gRootDiagnostic.lba = curLba;
    __atomic_fetch_add (prds ? &gDirectCommands : &gStagedCommands, 1, __ATOMIC_RELAXED);
    if (!prds) memcpy (slot.data, curSrc, chunk * 4096U);''',
        '''    const uint64_t curLba = lba + done;
    bool pooled = false;
    UfsSlot slot = {};
    if (hostSlotTakeWait (lockWaitUs, &slot, &pooled) == HostLockResult::Timeout) return kIOReturnBusy;
    if (!gHost.ready || gHost.poisoned) {
      hostSlotGive (slot, pooled);
      return kIOReturnNotReady;
    }
    gRootDiagnostic.lba = curLba;
    __atomic_fetch_add (prds ? &gDirectCommands : &gStagedCommands, 1, __ATOMIC_RELAXED);
    if (!prds) memcpy (slot.data, curSrc, chunk * 4096U);''',
        'hostWrite4k slot acquire')
    tail = once(
        tail,
        'status = hostScsiDir (slot, 0, cdb, 10, 1, chunk * 4096U, 15000000, &scsi, nullptr, prds, prds ? curSrc : nullptr);',
        'status = hostScsiDir (slot, 0, cdb, 10, 1, chunk * 4096U, commandTimeoutUs, &scsi, nullptr, prds, prds ? curSrc : nullptr);',
        'hostWrite4k timeout')
    tail = once(
        tail,
        '''static IOReturn hostSyncCache (void)
{
  if (!gHost.ready || (!gStoreOpen && !gLogOpen)) return kIOReturnNotReady;
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);''',
        '''static IOReturn hostSyncCache (uint32_t lockWaitUs = 0, uint32_t commandTimeoutUs = 10000000,
                               bool diagnostic = false)
{
  (void)diagnostic;
  if (!gHost.ready || (!gStoreOpen && !gLogOpen) || !commandTimeoutUs) return kIOReturnNotReady;
  bool pooled = false;
  UfsSlot slot = {};
  if (hostSlotTakeWait (lockWaitUs, &slot, &pooled) == HostLockResult::Timeout) return kIOReturnBusy;
  if (!gHost.ready || gHost.poisoned) {
    hostSlotGive (slot, pooled);
    return kIOReturnNotReady;
  }''',
        'hostSyncCache slot acquire')
    tail = once(
        tail,
        'status = hostScsiDir (slot, 0, cdb, 10, 0, 0, 10000000, &scsi);',
        'status = hostScsiDir (slot, 0, cdb, 10, 0, 0, commandTimeoutUs, &scsi);',
        'hostSyncCache timeout')
    root_commands = head + tail + '''
// kIOReturnBusy can mean either a bounded slot-wait timeout (no command was sent)
// or a busy controller (hostQuarantine already cleared ready/poisoned).  Only
// the former is safe for BootLog to retry as a transient round.
static int peridotUfsIoStatus (IOReturn status)
{
  if (status == kIOReturnSuccess) return PERIDOT_UFS_IO_OK;
  if (status == kIOReturnBusy && gHost.ready && !gHost.poisoned) return PERIDOT_UFS_IO_BUSY;
  return PERIDOT_UFS_IO_ERROR;
}
'''

    ufs = once(ufs, '#include "RootCommands.h"', '#include "PeridotRootCommands.h"', 'command include')
    ufs = once(
        ufs,
        '#include "RootDiagnostics.h"',
        '#include "RootDiagnostics.h"\n#include "PeridotUfsSnapshot.h"',
        'snapshot include')
    record = 'static IOReturn recordTransport (IOReturn result, uint32_t ocs)\n{'
    ufs = once(ufs, record, '''static struct peridot_ufs_failure gUfsFailure;

// Latch the latest real transport failure while its command metadata and
// hardware register evidence are still current.  Snapshots and successful
// commands only read this structure, so the failure evidence survives later
// activity.  Lock-wait timeouts never reach recordTransport.
static void latchUfsFailure (IOReturn result, uint32_t ocs)
{
  struct peridot_ufs_failure next = {};
  next.valid = 1U;
  next.category = gHost.poisoned ? PERIDOT_UFS_FAILURE_QUARANTINED : PERIDOT_UFS_FAILURE_RESPONSE;
  next.ready = gHost.ready ? 1U : 0U;
  next.poisoned = gHost.poisoned ? 1U : 0U;
  const UfsRootDiagnostics d = gRootDiagnostic;
  next.stage = d.stage;
  next.lba = d.lba;
  next.list = d.list;
  next.far = d.far;
  next.command = d.command;
  next.type = d.type;
  next.opcode = d.opcode;
  next.lun = d.lun;
  next.ocs = ocs;
  next.scsi = d.scsi;
  next.result = static_cast<uint32_t> (result);
  next.protocol = d.protocol;
  next.residual = d.residual;
  next.sense = d.sense;
  next.polls = d.polls;
  next.doorbell = d.doorbell;
  next.interrupt = d.interrupt;
  next.db_seen = d.dbSeen;
  next.interrupt_seen = d.isSeen;
  next.hcs = d.hcs;
  next.hce = d.hce;
  next.run_stop = d.runStop;
  next.ahit = d.ahit;
  gUfsFailure = next;
}

''' + record, 'failure latch')
    ufs = once(
        ufs,
        '  }\n  return result;\n}',
        '  }\n  if (result != kIOReturnSuccess) latchUfsFailure (result, ocs);\n  return result;\n}',
        'failure latch call')
    anchor = 'extern "C" int native_ufs_log_write (uint64_t rel, uint32_t blocks, const void *src)'
    ufs = once(ufs, anchor, '''enum { kLogLockWaitUs = 200000, kLogCommandTimeoutUs = 2000000 };

''' + anchor, 'log writer entry')
    ufs = once(
        ufs,
        'if (hostWrite4k (0, gLogRegionFirst + rel, chunk, src) != kIOReturnSuccess) return 0;',
        '''    const IOReturn status = hostWrite4k (0, gLogRegionFirst + rel, chunk, src, false,
                                         kLogLockWaitUs, kLogCommandTimeoutUs, true);
    if (status != kIOReturnSuccess) return peridotUfsIoStatus (status);''',
        'log write')
    ufs = once(
        ufs,
        'if (hostWrite4k (0, base + rel, chunk, src) != kIOReturnSuccess) return 0;',
        '''    const IOReturn status = hostWrite4k (0, base + rel, chunk, src, false,
                                         kLogLockWaitUs, kLogCommandTimeoutUs, true);
    if (status != kIOReturnSuccess) return peridotUfsIoStatus (status);''',
        'diagnostic export write')
    ufs = once(ufs, '''extern "C" int native_ufs_log_sync (void)
{
  return gLogRegionBlocks && hostSyncCache () == kIOReturnSuccess;
}''', '''extern "C" volatile uint32_t native_ufs_log_sync_attempts = 0;
extern "C" volatile uint32_t native_ufs_log_sync_failures = 0;
extern "C" int native_ufs_log_sync (void)
{
  if (!gLogRegionBlocks) return PERIDOT_UFS_IO_ERROR;
  __atomic_fetch_add (&native_ufs_log_sync_attempts, 1U, __ATOMIC_RELAXED);
  const IOReturn status = hostSyncCache (kLogLockWaitUs, kLogCommandTimeoutUs, true);
  const int result = peridotUfsIoStatus (status);
  if (result != PERIDOT_UFS_IO_OK) __atomic_fetch_add (&native_ufs_log_sync_failures, 1U, __ATOMIC_RELAXED);
  return result;
}''', 'log sync')
    ufs = once(ufs, 'static char gRootDiagnosticText[2500];', '''// Passive software snapshot for BootLog: no MMIO, allocation, command or
// blocking lock.  lock_state is 0=absent, 1=free and 2=held; lock_busy is
// this probe's boolean view.  Counters and the last real failure are latched
// separately from the live command fields so later activity cannot hide them.
extern "C" int native_ufs_runtime_snapshot (struct peridot_ufs_snapshot *out)
{
  if (!out) return 0;
  memset (out, 0, sizeof (*out));
  out->present = (gHost.hc || gHost.lock || gHost.ready || gHost.poisoned) ? 1U : 0U;
  out->ready = gHost.ready ? 1U : 0U;
  out->poisoned = gHost.poisoned ? 1U : 0U;
  out->host_panic = gHostPanic ? 1U : 0U;
  if (gHost.lock) {
    if (IOLockTryLock (gHost.lock)) {
      IOLockUnlock (gHost.lock);
      out->lock_state = 1;
    } else {
      out->lock_state = 2;
    }
  }
  out->lock_busy = out->lock_state == 2 ? 1U : 0U;
  const UfsRootDiagnostics d = gRootDiagnostic;
  out->stage = d.stage ? d.stage : "";
  out->lba = d.lba;
  out->command = d.command;
  out->type = d.type;
  out->opcode = d.opcode;
  out->lun = d.lun;
  out->ocs = d.ocs;
  out->scsi = d.scsi;
  out->result = d.result;
  out->protocol = d.protocol;
  out->residual = d.residual;
  out->sense = d.sense;
  out->polls = d.polls;
  out->doorbell = d.doorbell;
  out->interrupt = d.interrupt;
  out->db_seen = d.dbSeen;
  out->interrupt_seen = d.isSeen;
  out->diag_reads = static_cast<uint32_t> (d.reads);
  out->diag_failures = static_cast<uint32_t> (d.failures);
  out->reads = native_ufs_block_reads;
  out->failures = native_ufs_block_failures;
  out->lock_wait_timeouts = __atomic_load_n (&gHostLockWaitTimeouts, __ATOMIC_RELAXED);
  out->command_failures = __atomic_load_n (&gHostCommandFailures, __ATOMIC_RELAXED);
  out->log_io_failures = out->command_failures;
  out->log_sync_attempts = __atomic_load_n (&native_ufs_log_sync_attempts, __ATOMIC_RELAXED);
  out->log_sync_failures = __atomic_load_n (&native_ufs_log_sync_failures, __ATOMIC_RELAXED);
  out->last_failure = gUfsFailure;
  return 1;
}

static char gRootDiagnosticText[2500];''', 'runtime snapshot')
    return ufs, root_commands


def weak_defaults(source, seen=None):
    """Zero weak definitions for the weak imports of one diagnostic source.

    The kernel link cannot leave weak imports undefined, so components that are
    not built in get these defaults; a component's own definition wins. Data is
    zero, functions report absence: int returns -1, strings "", other scalars 0, pointers NULL.
    Hidden visibility keeps the static kernel link from binding them at run time.
    Callers may share ``seen`` across files to keep one definition per symbol
    while preserving each source's own header context.
    """
    import re
    lines, includes, structs = [], [], []
    seen = set() if seen is None else seen
    seen_includes, seen_structs = set(), set()
    text = source.read_text()
    for line in text.splitlines():
        line = line.strip()
        if not (line.startswith('extern ') and line.endswith('__attribute__((weak_import));')):
            continue
        decl = line[len('extern '):-len('__attribute__((weak_import));')].replace(
            '__attribute__((weak_import))', '').strip()
        call = re.match(r'^(.*?[\s*])([A-Za-z_]\w*)\s*\((.*)\)$', decl)
        if call and '(*' not in decl.split(call.group(2))[0]:
            name = call.group(2)
        else:
            pointer = re.search(r'\(\*\s*([A-Za-z_]\w*)\s*\)', decl)
            name = pointer.group(1) if pointer else re.search(
                r'([A-Za-z_]\w*)\s*(?:\[[^]]*\]\s*)*$', decl).group(1)
        if name in seen:
            continue
        seen.add(name)
        if call and '(*' not in decl.split(call.group(2))[0]:
            ret = call.group(1).strip()
            body = ('' if ret == 'void' else ' return -1;' if ret == 'int' else
                    ' return "";' if ret.replace(' ', '') in ('constchar*', 'char*') else ' return 0;')
            lines.append(f'__attribute__((weak, visibility("hidden"))) {decl} {{{body} }}')
        else:
            lines.append(f'__attribute__((weak, visibility("hidden"))) {decl};')
    # Quoted headers are resolved next to the source, which the generated file is not.
    for include in (l.replace('#include "', f'#include "{source.parent}/')
                    for l in text.splitlines() if l.startswith('#include')):
        if include not in seen_includes:
            seen_includes.add(include)
            includes.append(include)
    definitions = {match.group(1): match.group(0)
                   for match in re.finditer(r'^struct (\w+) \{[^;{}]*(?:;[^;{}]*)*\};', text, re.M)}
    emitted = set()
    def emit_struct(name):
        if name in emitted:
            return
        definition = definitions.get(name)
        if not definition:
            return
        emitted.add(name)
        for dependency in re.findall(r'struct (\w+)', definition):
            emit_struct(dependency)
        if definition not in seen_structs:
            seen_structs.add(definition)
            structs.append(definition)
    for name in sorted(set(re.findall(r'struct (\w+)', '\n'.join(lines)))):
        emit_struct(name)
    # The defaults keep the declarations' unnamed parameters.
    pragma = ['#pragma clang diagnostic ignored "-Wc23-extensions"']
    return '\n'.join(includes + structs + pragma + lines) + '\n'


def _command_with_mmd(command, depfile):
    """Ensure compilation emits a header-only dependency file via -MMD -MF."""
    cleaned = []
    skip_next = False
    for token in command:
        if skip_next:
            skip_next = False
            continue
        if token in ('-MF', '-MT', '-MQ', '-MJ'):
            skip_next = True
            continue
        if token in ('-MD', '-MMD', '-MP'):
            continue
        cleaned.append(token)
    cleaned.extend(['-MMD', '-MF', str(depfile)])
    return cleaned


def _parse_depfile(depfile, cwd):
    """Parse a clang/make .d dependency file into sorted absolute header paths."""
    raw = depfile.read_text(encoding='utf-8', errors='replace')
    unwrapped = raw.replace('\\\r\n', ' ').replace('\\\n', ' ')
    colon = -1
    i = 0
    while i < len(unwrapped):
        ch = unwrapped[i]
        if ch == '\\' and i + 1 < len(unwrapped):
            i += 2
            continue
        if ch == ':':
            colon = i
            break
        i += 1
    if colon < 0:
        raise ValueError(f'malformed depfile {depfile}')
    rhs = unwrapped[colon + 1:]
    paths = []
    token = []
    i = 0
    while i < len(rhs):
        ch = rhs[i]
        if ch == '\\' and i + 1 < len(rhs):
            token.append(rhs[i + 1])
            i += 2
            continue
        if ch == '$' and i + 1 < len(rhs) and rhs[i + 1] == '$':
            token.append('$')
            i += 2
            continue
        if ch.isspace():
            if token:
                paths.append(''.join(token))
                token = []
            i += 1
            continue
        token.append(ch)
        i += 1
    if token:
        paths.append(''.join(token))
    base = Path(cwd)
    resolved = set()
    for entry in paths:
        p = Path(entry)
        if not p.is_absolute():
            p = base / p
        resolved.add(str(p.resolve()))
    return sorted(resolved)


def _deps_fingerprint(dep_paths):
    """Return SHA-256 over every dependency path and its contents, or None if any is missing."""
    hasher = hashlib.sha256()
    for path_str in dep_paths:
        p = Path(path_str)
        if not p.is_file():
            return None
        hasher.update(path_str.encode('utf-8'))
        hasher.update(b'\0')
        hasher.update(hashlib.sha256(p.read_bytes()).digest())
        hasher.update(b'\n')
    return hasher.hexdigest()


def _stamp_matches_cache(stamp_path, depfile, identity):
    """Return True iff the JSON stamp matches command/source identity and all header deps."""
    if not stamp_path.is_file() or not depfile.is_file():
        return False
    try:
        payload = json.loads(stamp_path.read_text(encoding='utf-8'))
    except (ValueError, OSError):
        return False
    if payload.get('identity') != identity:
        return False
    deps = payload.get('deps')
    recorded_digest = payload.get('deps_sha256')
    if not isinstance(deps, list) or not recorded_digest:
        return False
    return _deps_fingerprint(deps) == recorded_digest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, default=ROOT)
    parser.add_argument('--device', type=Path)
    parser.add_argument('--storage-source', type=Path)
    parser.add_argument('--peridot-firmware-ufs', action='store_true')
    parser.add_argument('--policy-dir', type=Path,
                        help='Directory containing OS/ and SystemOS/ signed policies and verification.json')
    args = parser.parse_args()
    tree = args.tree.resolve()
    device = (args.device or tree).resolve()
    storage = (args.storage_source or tree / 'refer/IOStorageFamily').resolve()
    # The OS profile names the root images ([root]); kernel.py passes them in the environment.
    build_id = os.environ.get('UNIXNU_IPSW_BUILD')
    if not build_id:
        parser.error('UNIXNU_IPSW_BUILD is not set; run through unixnu build kernel')
    policies = (args.policy_dir or tree / f'build/verified-root-{build_id}')
    if not args.policy_dir and not policies.is_dir():
        # A clean checkout ships the signed headers in the assembled tree (scripts/policies, copied
        # from the device repository); the full block tables stay a local input of the userdata image.
        profile = os.environ.get('UNIXNU_OS_PROFILE')
        exact = tree / 'scripts/policies' / Path(profile).parent.name if profile else None
        shipped = ([exact] if exact and exact.is_dir() else
                   sorted(tree.glob(f'scripts/policies/*{build_id}')))
        if len(shipped) != 1:
            parser.error(f'no policy directory for {build_id}: pass --policy-dir or ship scripts/policies/*{build_id}')
        policies = shipped[0]
    policies = policies.resolve()
    # The resolved build tree links the device package as kits/peridot. An
    # explicit device checkout keeps package/ and drivers/ side by side.
    if device != tree:
        package_dirs = [device / 'package', device / 'kits/peridot', tree / 'kits/peridot', tree / 'package']
    else:
        package_dirs = [tree / 'kits/peridot', tree / 'package']

    def device_source(relative, *extra):
        for directory in list(extra) + package_dirs + [device, tree]:
            candidate = directory / relative
            if candidate.is_file():
                return candidate
        parser.error(f'{relative} not found under the device or build tree')
    if os.environ.get('UNIXNU_XNU_ARCH', 'arm64e') != 'arm64e':
        parser.error('This adapter requires an arm64e iPadOS profile')
    os.environ['UNIXNU_XNU_ARCH'] = 'arm64e'
    if int(os.environ.get('UNIXNU_IOS_VERSION', '0').split('.')[0]) < 26:
        parser.error('This adapter requires iPadOS 26 or later')
    diagnostics = os.environ.get('XNU_SOURCE_STORAGE_DIAG', '1').lower() not in ('0', 'n', 'no', 'false')
    sanitize = os.environ.get('XNU_SOURCE_STORAGE_SANITIZE', '1').lower() not in ('0', 'n', 'no', 'false')
    build = helper('source_compile', ROOT / 'scripts/build-sheng-source-drivers.py')
    headers = helper('source_headers', ROOT / 'scripts/prepare-storage-headers.py')
    target = helper('source_target', ROOT / 'scripts/kernel_target.py')
    out = tree / 'build/sheng-source-storage'
    out.mkdir(parents=True, exist_ok=True)
    header_report = headers.prepare(storage, '7edb88fbae296fb7c8ce2f64e115e116e566d51c', out / 'headers')
    # A bring-up image can carry one policy: the boot image must stay under the
    # 192 MiB fastboot limit, and the second table does not fit yet.
    tables_in_userdata = os.environ.get('XNU_SOURCE_STORAGE_TABLES', '') == 'userdata'
    selected = [name.strip() for name in (os.environ.get('UNIXNU_SOURCE_STORAGE_POLICIES') or os.environ.get('XNU_SOURCE_STORAGE_POLICIES', 'OS,SystemOS')).split(',')
                if name.strip() in ('OS', 'SystemOS', 'App')]
    if not selected:
        parser.error('UNIXNU_SOURCE_STORAGE_POLICIES names no policy')
    manifest_paths = [policies / name / 'manifest.bin' for name in selected]
    key = (policies / f'{selected[0]}/trusted-key.bin').read_bytes()
    if len(key) != 395 or any(key != (policies / f'{name}/trusted-key.bin').read_bytes() for name in selected):
        parser.error('All selected policies must share the same complete explicit owner anchor')
    manifests = []
    expected = {}
    for name, prefix in (('OS', 'UNIXNU_ROOT_OS'), ('SystemOS', 'UNIXNU_ROOT_SYSTEMOS'),
                         ('App', 'UNIXNU_ROOT_APP')):
        digest, identity = os.environ.get(prefix + '_SHA256'), os.environ.get(prefix + '_UUID')
        if name in selected and not (digest and identity):
            parser.error(f'the OS profile has no [root] {name.lower()}_image_sha256 and {name.lower()}_volume_uuid')
        expected[name] = (digest, identity and identity.upper())
    for path in manifest_paths:
        verification = json.loads(path.with_name('verification.json').read_text())
        digest, identity = expected[path.parent.name]
        if (not verification['real_c_signature_and_block_verification'] or
                verification['image_sha256'] != digest or verification['volume_uuid'] != identity or
                verification['trusted_key_sha256'] != hashlib.sha256(key).hexdigest()):
            parser.error(f'{path.parent.name}: require complete verification of the actual {build_id} image')
        # With the tables in userdata only the 544-byte signed header goes into the boot image;
        # NativeUfs reads "<window>.vroot" from the root image and vr_open checks it against the header.
        # A policy directory may ship manifest.header.bin, the header without the block tables: every
        # check below still runs on it, and the full tables stay a local input of the userdata image.
        header = path.with_name('manifest.header.bin')
        if tables_in_userdata and header.is_file():
            data = header.read_bytes()
            if len(data) != 544 or data[56:88].hex() != digest:
                parser.error(f'{header}: policy header does not describe the selected image')
            manifests.append(data)
        else:
            data = path.read_bytes()
            if len(data) < 544 or data[56:88].hex() != digest:
                parser.error(f'{path}: manifest does not describe the selected image')
            manifests.append(data[:544] if tables_in_userdata else data)
    cursor = 32 + 16 * len(manifests)
    table = bytearray()
    for data in manifests:
        table += struct.pack('<QQ', cursor, len(data))
        cursor += len(data)
    bundle = struct.pack('<8sQQQ', b'VROOTB01', 1, len(manifests), cursor) + table + b''.join(manifests)
    (out / 'root-policies.bin').write_bytes(bundle)
    # Only the independent trust anchor is linked into the kernel. The large
    # signed hash tables are a separate firmware handoff, authenticated in XNU.
    anchor = out / 'RootAnchor.c'
    anchor.write_text('#include <stdint.h>\nconst uint8_t verified_root_key[395] = {' +
                      ','.join(str(b) for b in key) + '};\n')
    base = out / 'IOBlockStorageDevice.cpp'
    original = (storage / 'IOBlockStorageDevice.cpp').read_text()
    macro = 'OSDefineMetaClassAndAbstractStructors(IOBlockStorageDevice,IOService)'
    if original.count(macro) != 1:
        parser.error('Pinned IOBlockStorageDevice registration macro changed')
    base.write_text(original.replace(macro, '''
extern "C" const OSMetaClass *native_source_storage_parent(void);
OSDefineMetaClassWithInit(IOBlockStorageDevice, IOService, )
IOBlockStorageDevice::MetaClass::MetaClass()
    : OSMetaClass("UniXNUBlockStorageDevice", native_source_storage_parent(), sizeof(IOBlockStorageDevice)) {}
OSDefineAbstractStructors(IOBlockStorageDevice, IOService)
OSDefineOperatorMethods(IOBlockStorageDevice)
'''))
    obj = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    cpp = json.loads((obj / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
    c = json.loads((obj / 'osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))
    # BSD sources (sys/proc.h, the system calls) take kern_exec's flags.
    bsd = json.loads((obj / 'bsd/DEVELOPMENT/kern_exec.o.json').read_text().strip().rstrip(','))
    bsd_sources = {'BootWatchdogPolicy.c', 'BootDiagExport.c'}
    includes = ['-I', str(out / 'headers/include'), '-I', str(ROOT / 'kits/VerifiedRoot/include'),
                '-I', str(ROOT / 'drivers/VirtioMmioBlock'), '-I', str(tree / '.cache/xnu-work/osfmk'),
                '-I', str(device / 'package'), '-I', str(tree / 'kits/peridot'),
                '-I', str(tree / 'package')]
    flags = ['-DNATIVE_UFS_SOURCE_API=1', '-DNATIVE_VERIFIED_BLOCK=1',
             '-DNATIVE_VERIFIED_BLOCK_MULTI_POLICY=1', '-DNATIVE_VERIFIED_POLICY_HANDOFF=1']
    # The RAM disk carries the Data seed; like NativeUfs its class registers with the source storage classes.
    ufs = device / 'drivers/ShengUfs/NativeUfs.cpp'
    if args.peridot_firmware_ufs:
        import uuid
        data_uuid = str(uuid.UUID(os.environ['XNU_OWNER_DATA_VOLUME_UUID'])).upper()
        flags.append(f'-DPERIDOT_DATA_UUID="{data_uuid}"')
        source = peridot_policy_reader(ufs.read_text())
        includes += ['-I', str(ufs.parent), '-I', str(ROOT / 'scripts')]
        marker = '  UfsSmmuPlan plan = planUfsSmmu ('
        header = '#include "SmmuTakeover.h"'
        if source.count(marker) != 1 or source.count(header) != 1:
            parser.error('Unexpected NativeUfs SMMU implementation')
        source = source.replace(header, header + '\n#include "peridot_ufs.h"')
        source = source.replace(marker, '''  if (stream == 0x60) {
    const char *error = peridotFirmwareUfs(dma, bytes,
      [smmu](unsigned off) { return read32(smmu, off); }, report);
    if (error) panic("Peridot UFS firmware mapping: %s", error);
    return;
  }
''' + marker)
        # Only probe 10 may inspect the first Android block. All root publication
        # and storage geometry must come from the separate unixnu partition.
        layout = peridot_layout((ufs.parent / 'RootLayout.h').read_text())
        (out / 'PeridotLayout.h').write_text(layout)
        begin = source.index('  if (probe == 10) {')
        end = source.index('  if (probe == 11) {', begin)
        inspect = source[begin:end]
        call = 'findRootLayout (layout, &why)'
        if inspect.count(call) != 1 or source.count('#include "RootLayout.h"') != 1:
            parser.error('Unexpected NativeUfs layout probe')
        inspect = inspect.replace(call, 'peridotFindLayout (layout, &why, "userdata")')
        source = source[:begin] + inspect + source[end:]
        # The D17AP 24A446 windows are raw APFS containers. Probe 11 must
        # distinguish a valid pair from a successful read of unrelated data.
        begin = source.index('  if (probe == 11) {')
        end = source.index('  if (probe == 14) {', begin)
        probe = source[begin:end]
        result = '    panic ("NATIVE_UFS root windows\\n"'
        if probe.count(result) != 1 or probe.count('seen[index] = 1;') != 1:
            parser.error('Unexpected ShengUfs window probe')
        probe = probe.replace('seen[index] = 1;', '''seen[index] = 1;
        if (!memcmp(gScratch + 32, "NXSB", 4) && le32(gScratch + 36) == 4096 &&
            le64(gScratch + 40) == layout->window[index].size / 4096 &&
            !(layout->window[index].size & 4095)) seen[index] = 2;''')
        windows = len(selected)
        if windows == 2:
            replacement = '''    if (!layout->manifestStatus && layout->windows == 2 && layout->objects == 2 &&
        !strcmp(layout->window[0].name, "OS") && !strcmp(layout->window[1].name, "SystemOS") &&
        !strcmp(layout->object[0].name, "OS.vroot") && !strcmp(layout->object[1].name, "SystemOS.vroot") &&
        seen[0] == 2 && seen[1] == 2) {
      panic ("PERIDOT_APFS_PAIR_OK");
    }
'''
        else:
            # Batch 2B: a third App window (and its optional trust cache object)
            # is accepted; the two-window text above stays byte-identical.
            windows_checks = ' &&\n        '.join(
                f'!strcmp(layout->window[{index}].name, "{name}")'
                for index, name in enumerate(selected))
            object_checks = ' &&\n        '.join(
                f'!strcmp(layout->object[{index}].name, "{name}.vroot")'
                for index, name in enumerate(selected))
            seen_checks = ' && '.join(f'seen[{index}] == 2' for index in range(windows))
            objects = (f'(layout->objects == {windows} || (layout->objects == {windows + 1} && '
                       f'!strcmp(layout->object[{windows}].name, "AppTrustCache")))')
            replacement = (
                f'    if (!layout->manifestStatus && layout->windows == {windows} &&\n'
                f'        {objects} &&\n'
                f'        {windows_checks} &&\n'
                f'        {object_checks} &&\n'
                f'        {seen_checks}) {{\n'
                f'      panic ("PERIDOT_APFS_PAIR_OK");\n'
                f'    }}\n')
        probe = probe.replace(result, replacement + result)
        source = peridot_media_diagnostics(source[:begin] + probe + source[end:], windows=len(selected))
        source = source.replace('#include "RootLayout.h"', '#include "PeridotLayout.h"')
        source = source.replace('no valid root manifest in userdata', 'no valid root manifest in unixnu')
        source = source.replace('LUN 0 userdata window', 'LUN 0 unixnu window')
        source, root_commands = peridot_bounded_log_io(
            source, (ufs.parent / 'RootCommands.h').read_text())
        (out / 'PeridotRootCommands.h').write_text(root_commands)
        ufs = out / 'NativeUfs.cpp'
        ufs.write_text(source)
    sources = [base, ufs, ROOT / 'drivers/RamBlock/NativeRamBlock.cpp',
               device_source('SourceStorage.cpp'), device_source('SourceRootPolicies.cpp'),
               device_source('SourceRootBinding.cpp'), device_source('BootReset.c'),
               ROOT / 'kits/VerifiedRoot/src/verified_root.c',
               ROOT / 'kits/VerifiedRoot/adapters/xnu_crypto.c', anchor]
    diagnostic_sources = []
    if diagnostics:
        diagnostic_sources.append(device_source('BootLog.c'))
    if diagnostics and int(os.environ['UNIXNU_IOS_VERSION'].split('.')[0]) >= 27:
        # The source path does not run BootProgress's process worker. Reuse its
        # native capture code in a separate worker owned by the UFS log.
        flags.append('-DNATIVE_BOOT_PROCESS_CAPTURE=1')
        diagnostic_sources += [device_source(name) for name in
                               ('BootProcessProbe.c', 'BootUiTraceProbe.c', 'BootProcessWorker.c')]
        # The launchd job policy (sheng-disable-watchdogd, sheng-lite, sheng-disable-jobs, sheng-setup) that BootProgress carries on
        # iPadOS 17; the kernel runs it after the Data mount.
        diagnostic_sources.append(device_source('BootWatchdogPolicy.c'))
        # The diagnostic file export (sheng-diag-export): the unified log, crash reports and a screenshot, read through the VFS.
        diagnostic_sources.append(device_source('BootDiagExport.c'))
    if diagnostic_sources:
        seen_defaults = set()
        for index, source in enumerate(diagnostic_sources):
            defaults = out / f'BootDiagnosticDefaults-{index}-{source.stem}.c'
            contents = weak_defaults(source, seen_defaults)
            sources.append(source)
            if any(line.startswith('__attribute__((weak,') for line in contents.splitlines()):
                defaults.write_text(contents)
                sources.append(defaults)
                if source.name in bsd_sources:
                    bsd_sources.add(defaults.name)
    objects, inputs = [], {}
    cached_objects = 0
    objcopy = shutil.which('llvm-objcopy') or '/opt/homebrew/opt/llvm/bin/llvm-objcopy'
    for source in sources:
        record = (bsd if source.name in bsd_sources else c) if source.suffix == '.c' else cpp
        # Stamp key includes flag fingerprint so component-ShengUfs (no firmware ufs)
        # and archive-19 (--peridot-firmware-ufs) do not clobber each other's cache.
        flag_key = hashlib.sha256(json.dumps({
            'peridot_firmware_ufs': bool(getattr(args, 'peridot_firmware_ufs', False)),
            'policy_dir': str(getattr(args, 'policy_dir', '')),
            'diagnostics': bool(diagnostics),
            'sanitize': bool(sanitize),
            'cflags': os.environ.get('CFLAGS', ''),
            'cppflags': os.environ.get('CPPFLAGS', ''),
            'arm_amp': os.environ.get('__ARM_AMP__', ''),
        }, sort_keys=True).encode()).hexdigest()[:10]
        # Object files must be variant-specific too. A shared NativeUfs.o let the
        # later non-firmware component overwrite the firmware object, and the
        # firmware stamp then reused that unpatched object.
        output = out / (source.stem + '.' + flag_key + '.o')
        depfile = out / (source.stem + '.' + flag_key + '.d')
        command = build.compile_command(record, source, output, includes, flags)
        if not sanitize:
            command = [argument for argument in command if not argument.startswith('-fsanitize')]
        # Clang 24 warns about XNU's type-safe kalloc designated initializer
        # omitting the newer kt_zearly field.  The zero-initialised omitted
        # field is intentional; keep the warning visible without turning it
        # into a build failure for every C++ storage source.
        if source.suffix != '.c':
            command.append('-Wno-error=missing-designated-field-initializers')
        if source == base:
            command.append('-Wno-error')
        command = _command_with_mmd(command, depfile)
        stamp = out / (source.stem + '.' + flag_key + '.stamp')
        identity = hashlib.sha256(
            source.read_bytes() + bytes([0]) + json.dumps(command).encode() + bytes([0]) +
            json.dumps({
                'cflags': os.environ.get('CFLAGS', ''),
                'cppflags': os.environ.get('CPPFLAGS', ''),
                'arm_amp': os.environ.get('__ARM_AMP__', ''),
                'cwd': str(record['directory']),
            }, sort_keys=True).encode() + bytes([0]) + source.name.encode()
        ).hexdigest()
        late_names = ('IOBlockStorageDevice.cpp', 'NativeUfs.cpp', 'NativeRamBlock.cpp')
        final_output = output.with_name(output.name[:-2] + '.late.o') if source.name in late_names else output
        if final_output.is_file() and _stamp_matches_cache(stamp, depfile, identity):
            cached_objects += 1
            objects.append(final_output)
            inputs[str(source)] = build.sha(source)
            continue
        depfile.unlink(missing_ok=True)
        result = subprocess.run(command, cwd=record['directory'], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (out / (source.stem + '.command.json')).write_text(json.dumps(command, indent=2) + chr(10))
        (out / (source.stem + '.log')).write_text(result.stdout)
        if result.returncode:
            stamp.unlink(missing_ok=True)
            raise SystemExit(result.stdout[-6000:])
        target.check_object(output.read_bytes(), source.name)
        if source.name in late_names:
            late = output.with_name(output.name[:-2] + '.late.o')
            subprocess.run([objcopy, '--remove-section=__DATA,__mod_init_func',
                            f'--globalize-symbol=__GLOBAL__sub_I_{source.name}', output, late], check=True)
            output = late
        deps = _parse_depfile(depfile, record['directory']) if depfile.is_file() else []
        deps_sha = _deps_fingerprint(deps) if deps else None
        if deps_sha is None:
            stamp.unlink(missing_ok=True)
        else:
            stamp.write_text(json.dumps({
                'identity': identity,
                'deps': deps,
                'deps_sha256': deps_sha,
            }, indent=2) + chr(10))
        objects.append(output)
        inputs[str(source)] = build.sha(source)
    archive = out / 'libShengSourceStorage.a'
    manifest = hashlib.sha256(chr(10).join(obj.name for obj in objects).encode()).hexdigest()
    manifest_path = out / 'archive-objects.sha256'
    if (archive.is_file() and manifest_path.is_file() and manifest_path.read_text().strip() == manifest
            and cached_objects == len(objects)):
        print(f'Reusing unchanged archive {archive.name} ({cached_objects}/{len(objects)} objects cached)', flush=True)
    else:
        archive.unlink(missing_ok=True)
        subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)
        manifest_path.write_text(manifest + chr(10))
        print(f'{cached_objects}/{len(objects)} objects cached before archiving', flush=True)
    # Keep the catalog's archive output stable for the resolved-tree copier.
    catalog_output = tree / 'build/sheng-ufs/libShengUfs.a'
    catalog_output.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(archive, catalog_output)
    report = dict(archive=str(archive), archive_sha256=build.sha(archive), sources=inputs,
                  headers=header_report, target=target.TRIPLE,
                  policy_bundle_sha256=build.sha(out / 'root-policies.bin'),
                  trusted_key_sha256=hashlib.sha256(key).hexdigest(), runtime_qualified=False)
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(archive)


if __name__ == '__main__':
    main()
