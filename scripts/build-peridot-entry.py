#!/usr/bin/env python3
"""Package the peridot native XNU entry test after build-peridot-wsl.sh."""
import argparse
import json
import os
import re
from pathlib import Path
import struct
import subprocess
import tempfile
import tomllib
from types import SimpleNamespace

from unixnu import bootimg, kernel, payload, ipsw
from unixnu.config import parse_config
from unixnu.util import sha256_file
from peridot_build_gate import BuildGateError, validate_fileset_candidate
from peridot_cpu import stage_armcpu
from peridot_data import inspect_data
from peridot_recovery import autoreset_metadata

WATCHDOG_IDLE_SECONDS = 420
WATCHDOG_MAX_SECONDS = 900
WATCHDOG_RESET_GRACE_SECONDS = 8
WATCHDOG_RESET_REASON_IDLE = 0xA11D0001
WATCHDOG_RESET_REASON_ABSOLUTE = 0xA11D0002
WATCHDOG_RESET_REASON_OWNED_MUTEX = 0xA11D0003
SHENG_AUTORESET_DEFAULT_SECONDS = 90
DEFAULT_TRACE_ROLE3 = 'launchd_cache_loader'
DEFAULT_TRACE_ROLE4 = 'prng_seedctl'
WATCHDOG_SCRATCH_OFFSETS = {
    'event_word': -4,
    'commit_word': -8,
    'shown_word': -12,
    'reset_reason': -16,
    'heartbeat': -20,
    'last_grid': -24,
    'fatal_word': -36,
}


def clear_free_clusters(path):
    # mformat can leave host-dependent bytes in the last free sector.
    volume = bytearray(path.read_bytes())
    sector, spc, reserved, fats, entries = struct.unpack_from('<HBHBH', volume, 11)
    fat16_sectors = struct.unpack_from('<H', volume, 22)[0]
    cluster = spc * sector
    if fat16_sectors:
        fat_size = fat16_sectors * sector
        first = reserved * sector + fats * fat_size + ((entries * 32 + sector - 1) // sector) * sector
        count = (len(volume) - first) // cluster
        if not 4085 <= count < 65525 or (count + 2) * 2 > fat_size:
            raise ValueError('Expected a FAT16 volume')
        for index in range(count):
            if not struct.unpack_from('<H', volume, reserved * sector + 2 * (index + 2))[0]:
                offset = first + index * cluster
                volume[offset:offset + cluster] = bytes(cluster)
    else:
        fat32_sectors = struct.unpack_from('<I', volume, 36)[0]
        fat_size = fat32_sectors * sector
        first = reserved * sector + fats * fat_size
        count = (len(volume) - first) // cluster
        if fat32_sectors == 0 or count < 65525 or (count + 2) * 4 > fat_size:
            raise ValueError('Expected a FAT16 or FAT32 volume')
        for index in range(count):
            if not (struct.unpack_from('<I', volume, reserved * sector + 4 * (index + 2))[0] & 0x0FFFFFFF):
                offset = first + index * cluster
                volume[offset:offset + cluster] = bytes(cluster)
    path.write_bytes(volume)


repo = Path(__file__).resolve().parents[1]
cache = Path.home() / '.cache/peridot27'
artifacts = repo / 'out/artifacts'


def merge_dict(target, source):
    for key, value in source.items():
        if isinstance(value, dict) and isinstance(target.get(key), dict):
            merge_dict(target[key], value)
        else:
            target[key] = value


def append_unique(target, values):
    for value in values:
        if value not in target:
            target.append(value)


def normalize_kernel_args(values):
    normalized = []
    index_by_key = {}
    for value in values:
        key = value.split('=', 1)[0]
        if key == 'bt-transport-override':
            normalized.append(value)
            continue
        if key in index_by_key:
            normalized[index_by_key[key]] = value
        else:
            index_by_key[key] = len(normalized)
            normalized.append(value)
    return normalized


parser = argparse.ArgumentParser()
parser.add_argument('--status', type=Path,
                    help='unixnu status JSON (default: driver-fileset status with --fileset, otherwise out/logs/status.json)')
parser.add_argument('--ipsw-trust', action='store_true',
                    help='include both pinned official trust caches for the selected OS donor')
parser.add_argument('--owner-trust-cache', type=Path,
                    help='trust bundle whose first two modules are the pinned official caches followed by owner modules')
parser.add_argument('--gpu-addon', type=Path, help='NGPUADD2 owner GPU addon passed to the kernel payload')
parser.add_argument('--cpu-init', type=int, choices=(3, 16), help='reset delay after the selected call')
parser.add_argument('--panic-only', action='store_true',
                    help='build a fileset panic-screen capture without the CPU1 timed reset')
bootstrap = ('vm_mem_bootstrap', 'console_init', 'machine_init', 'thread_init')
thread = ('sched_startup', 'device_service_create', 'PE_init_iokit', 'vm_commpage_init', 'mac_policy_initmach',
          'trust_cache_runtime_init', 'load_static_trust_cache', 'machine_lockdown', 'PE_lockdown_iokit')
bsd = ('kauth_init', 'IOKitInitializeTime', 'kminit', 'IOKitBSDInit', 'IOFindBSDRoot')
dt_calls = {
    'dtPlane': '__ZN15IORegistryEntry9makePlaneEPKc',
    'dtLock': '_IOLockAlloc',
    'dtRootTable': '__ZL18MakeReferenceTablePK13OpaqueDTEntryb',
    'dtIterator': '_SecureDTInitEntryIterator',
    'dtRegistryRoot': '__ZN15IORegistryEntry15getRegistryRootEv',
    'dtLookup': '__ZN15IORegistryEntry8fromPathEPKcPK15IORegistryPlanePcPiPS_',
}
iokit = {
    **dt_calls,
    'IOLibInit': '_IOLibInit',
    'OSlibkernInit': '_OSlibkernInit',
    'IOMachPortInitialize': '__Z20IOMachPortInitializev',
    'interruptAccountingInit': '__Z23interruptAccountingInitv',
    'platformAlloc': '__ZN22IOPlatformExpertDevicenwEm',
    'platformCtor': '__ZN22IOPlatformExpertDeviceC1Ev',
    'deviceTreeAlloc': '__Z17IODeviceTreeAllocPv',
    'matchingWorkLoop': '__ZN10IOWorkLoop8workLoopEv',
}
cpu_calls = {
    'armCpuProbe': ('_ZN6ArmCpu5probeEP9IOServicePi', '_ml_get_boot_cpu_number'),
    'armCpuStart': ('_ZN6ArmCpu5startEP9IOService', '_ml_get_boot_cpu_number'),
    'armCpuGic': ('_ZN6ArmCpu5startEP9IOService', '__ZN6ArmCpu17wakeRedistributorEb'),
    # With cpus=1 the boot CPU drains the pending list after registerService().
    'armCpuRegistered': ('_ZN6ArmCpu5startEP9IOService', '__ZN6ArmCpu12drainPendingEv'),
}
diagnostic = parser.add_mutually_exclusive_group()
diagnostic.add_argument('--panic-screen', action='store_true', help='display kernel panics on the framebuffer')
diagnostic.add_argument('--timer', action='store_true',
                        help='reserve CPU1 for the bounded progress watchdog, no checkpoint runs a self-test')
parser.add_argument('--checkpoint', choices=('PE_init_platform', 'ml_parse_cpu_topology',
                    'thread_bootstrap', 'rtclock_early_init', 'arm_vm_init', 'PE_init_cpu', *bootstrap, *thread,
                    *iokit, 'InitIOKit', *bsd, *cpu_calls, 'trustFirstPanic', 'unmappedPanic'))
parser.add_argument('--fileset', action='store_true',
                    help='temporary driver collection checkpoint; unqualified candidates need '
                         '--allow-unqualified-fileset')
parser.add_argument(
    '--allow-unqualified-fileset',
    action='store_true',
    help='allow an explicitly experimental loadable=false fileset in a temporary diagnostic image',
)
parser.add_argument('--artifact-label', metavar='LABEL',
                    help='append a filesystem-safe version label to the artifact directory')
parser.add_argument('--progress-grid', action='store_true', help='display BSD call sites until a fatal grid replaces them')
early_reset = parser.add_mutually_exclusive_group()
early_reset.add_argument('--reset-at-mmu-enable', action='store_true',
                         help='diagnostic image for checking the first translated instructions')
early_reset.add_argument('--reset-at-arm-init', action='store_true',
                         help='diagnostic image for checking entry to arm_init')
early_reset.add_argument('--reset-before-platform-init', action='store_true',
                         help='diagnostic image for checking the first platform init call')
early_reset.add_argument('--reset-symbol', metavar='SYMBOL',
                         help='stage 4 reset after this call returns, keeping the progress grid')
parser.add_argument('--reset-symbol-in', metavar='FUNCTION', default='arm_init',
                    help='function that calls --reset-symbol (default: arm_init)')
parser.add_argument('--lock-grid', action='store_true',
                    help='capture LR entering lock assertion helpers in fatal diagnostics')
storage = parser.add_mutually_exclusive_group()
storage.add_argument('--ufs-inspect', action='store_true', help='read-only NativeUfs clock and controller register inspection')
storage.add_argument('--ufs-layout', action='store_true', help='NativeUfs probe 10: adopt queue and read GPT and userdata header')
storage.add_argument('--ufs-windows', action='store_true', help='NativeUfs probe 11: read dedicated unixnu manifest and volume headers')
storage.add_argument('--ufs-media', action='store_true', help='NativeUfs probe 12: publish verified media')
storage.add_argument('--ufs-root', action='store_true', help='Start read-only OS windows and select the profile root UUID')
parser.add_argument('--caller-shift', type=int, choices=range(2, 25))
parser.add_argument('--sheng-log', action='store_true',
                    help='enable the persistent 32 MiB BootLog window in the unixnu tail')
parser.add_argument('--sheng-log-sync', action='store_true',
                    help='request a bounded SYNCHRONIZE CACHE after each persistent log round (default: off)')
parser.add_argument('--sheng-autoreset', type=int, default=None, metavar='SECONDS',
                    help='reset back to bootloader after SECONDS of BootLog time; '
                         '0 disables (default: 90 with --sheng-log)')
parser.add_argument('--sheng-diag', action='store_true',
                    help='enable process-stack capture and a bounded diagnostic export before the watchdog reset')
parser.add_argument('--sheng-diag-export', type=int, default=65, metavar='SECONDS',
                    help='diagnostic export time in log seconds; 0 keeps rings/traces without export (default: 65)')
parser.add_argument('--sheng-diag-full', action='store_true',
                    help='use the full VFS/cache/process diagnostic export instead of the default ring-only snapshot')
parser.add_argument('--no-ui-focus2', action='store_true',
                    help='omit the SpringBoard boot-ui-focus2 arg to save kernel boot-arg budget')
parser.add_argument('--watchdog-idle', type=int, default=WATCHDOG_IDLE_SECONDS,
                    metavar='SECONDS',
                    help=f'CPU guard idle reset limit (default: {WATCHDOG_IDLE_SECONDS})')
parser.add_argument('--watchdog-max', type=int, default=WATCHDOG_MAX_SECONDS,
                    metavar='SECONDS',
                    help=f'CPU guard absolute reset limit (default: {WATCHDOG_MAX_SECONDS})')
parser.add_argument('--watchdog-grace', type=int, default=WATCHDOG_RESET_GRACE_SECONDS,
                    metavar='SECONDS',
                    help=f'delay before reset after recording the reason (default: {WATCHDOG_RESET_GRACE_SECONDS})')
parser.add_argument('--trace-role3', default=DEFAULT_TRACE_ROLE3,
                    help='third focused diagnostic process (after launchd and backboardd)')
parser.add_argument('--trace-role4', default=DEFAULT_TRACE_ROLE4,
                    help='fourth focused diagnostic process (after SpringBoard)')
parser.add_argument('--trace-sysctl', action='store_true',
                    help='log userland sysctl-by-name lookups that return ENOENT')
parser.add_argument('--pmgr-check', action='store_true', help='Check original PMGR registration after both media UUIDs')
parser.add_argument('--data-ramdisk', type=Path, help='Packed volatile APFS Data seed matching the built kernel')
parser.add_argument('--legacy-display-scale', type=int, choices=(1, 2, 3),
                    help='publish the boot GOP through the legacy display path at this logical UI scale')
parser.add_argument('--no-display-grid', action='store_true',
                    help='disable green debug grid framebuffer overlay while retaining CPU1 watchdog heartbeat')
parser.add_argument('--kernel-arg', action='append', default=[], metavar='ARG',
                    help='append/override a kernel boot-arg for A/B testing (repeatable)')
args = parser.parse_args()
if args.no_display_grid and not args.progress_grid:
    parser.error('--no-display-grid requires --progress-grid')
if args.status is not None:
    status_path = args.status.resolve()
elif args.fileset:
    status_path = repo / 'out/artifacts/driver-fileset/status.json'
else:
    status_path = repo / 'out/logs/status.json'
if not status_path.is_file():
    raise SystemExit(f'Missing build status {status_path}; run the matching build-peridot-wsl.sh first')
status = json.loads(status_path.read_text())
board = status['board']
device_config = tomllib.loads((repo / 'board.toml').read_text())
OS_DONORS = (('ios-27.0.1-24A446', 'd17ap'), ('ios-27.0.1-24A446-v57ap', 'v57ap'))
profile = board.get('board', {}).get('os_profile')
donor_by_profile = dict(OS_DONORS)
if status['name'] != 'peridot' or profile not in donor_by_profile:
    raise SystemExit(f'Rebuild peridot for a supported 24A446 OS profile first (got {profile!r})')
donor = donor_by_profile[profile]
profile_override = device_config.get('os_overrides', {}).get(profile, {})
if device_config.get('payload', {}).get('pmgr_arg'):
    board.setdefault('payload', {})['pmgr_arg'] = device_config['payload']['pmgr_arg']
merge_dict(board.setdefault('payload', {}).setdefault('adt', {}),
           device_config.get('payload', {}).get('adt', {}))
merge_dict(board.setdefault('adt', {}),
           device_config.get('adt', {}))
# Re-apply the selected profile override after the top-level D17AP-compatible
# fields so root UUID, system-volume auth and kernel args follow the donor.
for section in ('payload', 'adt'):
    if isinstance(profile_override.get(section), dict):
        merge_dict(board.setdefault(section, {}), profile_override[section])
if profile_override.get('payload', {}).get('adt'):
    merge_dict(board.setdefault('payload', {}).setdefault('adt', {}),
               profile_override['payload']['adt'])
if device_config.get('device_tree'):
    board['device_tree'] = dict(device_config['device_tree'])
if device_config.get('board', {}).get('soc_source'):
    board['soc_source'] = device_config['board']['soc_source']
OFFICIAL_TRUST_MEMBERS = {
    'd17ap': ('043-69323-664.dmg.aea.trustcache', '043-70208-711.dmg.aea.trustcache'),
    'v57ap': ('043-70219-666.dmg.aea.trustcache', '043-69319-711.dmg.aea.trustcache'),
}
POLICY_DIRS = {
    'd17ap': 'ios-27.0.1-24A446',
    'v57ap': 'ios-27.0.1-24A446-v57ap',
}
PROFILE_DIRS = {
    'd17ap': repo / 'profiles/os/ios-27.0.1-24A446',
    'v57ap': repo / 'os-profiles/ios-27.0.1-24A446-v57ap',
}
policy_dir_name = POLICY_DIRS[donor]
uefi = cache / 'fw/Mu-Silicium'
tree = Path(status['output']) / 'tree'
native = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf'
standalone = artifacts / 'kernel/peridot-standalone.macho'
if standalone.is_file():
    native = standalone
fd = artifacts / 'firmware-only/SILICIUM_UEFI.fd'
if args.sheng_autoreset is None:
    args.sheng_autoreset = (
        SHENG_AUTORESET_DEFAULT_SECONDS if args.sheng_log else 0
    )
if args.lock_grid and (not args.progress_grid or args.panic_only):
    parser.error('--lock-grid requires timed progress diagnostics')
if args.panic_only:
    if args.timer:
        parser.error('--panic-only cannot be combined with --timer')
    args.panic_screen = True
if args.owner_trust_cache and not args.ipsw_trust:
    parser.error('--owner-trust-cache requires --ipsw-trust to verify the two official modules')
if args.gpu_addon and not args.owner_trust_cache:
    parser.error('--gpu-addon requires --owner-trust-cache for the exact addon executables')
if args.gpu_addon and not args.gpu_addon.is_file():
    parser.error(f'GPU addon not found: {args.gpu_addon}')
if args.gpu_addon and args.gpu_addon.read_bytes()[:8] != b'NGPUADD2':
    parser.error(f'not an NGPUADD2 GPU addon: {args.gpu_addon}')
if args.owner_trust_cache and not args.owner_trust_cache.is_file():
    parser.error(f'owner trust cache not found: {args.owner_trust_cache}')
if args.data_ramdisk and not (args.fileset and (args.pmgr_check or args.ufs_root or args.progress_grid)):
    parser.error('--data-ramdisk requires --fileset and either --pmgr-check, --ufs-root or --progress-grid')
if args.legacy_display_scale and not (args.fileset and args.ufs_root):
    parser.error('--legacy-display-scale requires --fileset --ufs-root')
if args.sheng_log and not (args.fileset and args.ufs_root):
    parser.error('--sheng-log requires --fileset --ufs-root')
if args.sheng_diag and not args.sheng_log:
    parser.error('--sheng-diag requires --sheng-log')
if args.sheng_log_sync and not args.sheng_log:
    parser.error('--sheng-log-sync requires --sheng-log')
if args.sheng_autoreset and not args.sheng_log:
    parser.error('--sheng-autoreset requires --sheng-log')
if not 0 < args.watchdog_idle <= args.watchdog_max <= 1800:
    parser.error('watchdog limits must satisfy 0 < idle <= max <= 1800')
if not 0 <= args.watchdog_grace <= 30:
    parser.error('watchdog grace must be between 0 and 30 seconds')
if not 0 <= args.sheng_autoreset < args.watchdog_idle:
    parser.error(
        '--sheng-autoreset must be 0 (disabled) or between 1 and '
        f'{args.watchdog_idle - 1} seconds so the BootLog timer fires '
        'before the CPU1 idle watchdog'
    )
if args.sheng_diag_full and not args.sheng_diag:
    parser.error('--sheng-diag-full requires --sheng-diag')
if not 0 <= args.sheng_diag_export <= 86400:
    parser.error('--sheng-diag-export must be between 0 and 86400 seconds')
if args.sheng_diag_export != 65 and not args.sheng_diag:
    parser.error('--sheng-diag-export requires --sheng-diag')
if args.pmgr_check and not (args.ufs_media and args.fileset):
    parser.error('--pmgr-check requires --fileset --ufs-media')
ufs_probe = next((number for enabled, number in ((args.ufs_inspect, 2), (args.ufs_layout, 10),
                 (args.ufs_windows, 11), (args.ufs_media, 12), (args.ufs_root, 0)) if enabled), None)
if ufs_probe is not None and not args.progress_grid:
    parser.error('UFS inspection requires the timed progress grid')
if args.progress_grid and (args.checkpoint != 'unmappedPanic' or args.caller_shift is not None):
    parser.error('progress grid requires the unmappedPanic grid')
if (args.reset_at_mmu_enable or args.reset_at_arm_init or args.reset_before_platform_init) and not (
        args.ufs_root and args.timer and args.progress_grid):
    parser.error('the early reset checkpoint requires the timed UFS root probe')
if args.reset_symbol and not (args.fileset and args.timer and args.progress_grid and args.ufs_root):
    parser.error('--reset-symbol requires the timed fileset progress-grid probe')
if args.reset_symbol and args.cpu_init != 3:
    parser.error('--reset-symbol requires --cpu-init 3')
if args.reset_symbol_in != 'arm_init' and not args.reset_symbol:
    parser.error('--reset-symbol-in requires --reset-symbol')
if args.reset_symbol and args.reset_symbol.startswith('_'):
    parser.error('--reset-symbol takes the source name without a leading underscore')
if args.caller_shift is not None and args.checkpoint != 'unmappedPanic':
    parser.error('caller timing requires unmappedPanic')
if args.allow_unqualified_fileset and not args.fileset:
    parser.error('--allow-unqualified-fileset requires --fileset')
if args.fileset:
    if not ((args.timer or args.panic_only) and args.ipsw_trust and args.cpu_init == 3):
        parser.error('--fileset requires --timer or --panic-only, --ipsw-trust and --cpu-init 3')
    artifacts /= 'driver-fileset'
    fd = artifacts / 'firmware-only/SILICIUM_UEFI.fd'
    collection = artifacts / 'kernel/peridot-ios27-kernel.macho'
    release_native = tree / 'build/xnu/fileset-reference/mach.release.bcm2837.unstripped.noctf'
    development_native = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf'
    plan = json.loads(collection.with_suffix('.json').read_text())
    try:
        gate = validate_fileset_candidate(
            collection,
            plan,
            allow_unqualified=args.allow_unqualified_fileset,
        )
    except BuildGateError as error:
        raise SystemExit(str(error)) from error
    if sha256_file(release_native) == plan['inputs']['native_sha256']:
        native = release_native
    elif development_native.is_file() and sha256_file(development_native) == plan['inputs']['native_sha256']:
        native = development_native
    else:
        raise SystemExit('Rebuild the fileset and matching native symbols first')
    # Use the RELEASE reference for probe symbols. Its link layout matches the
    # fileset candidate, whereas the DEVELOPMENT build can contain additional
    # bring-up code that shifts core functions outside the candidate segments.
    # The probe reserves candidate __DATA scratch when release-only symbols
    # such as _boot_progress_ext are absent.
    probe_symbols = native
    if not probe_symbols.is_file():
        raise SystemExit(f'probe symbol kernel not found: {probe_symbols}')
    if args.pmgr_check and (plan['stubbed'].get('com.apple.driver.ApplePMGR') or
                            b'PERIDOT_PMGR_CLASSES_READY' not in collection.read_bytes()):
        raise SystemExit('Rebuild with PMGR diagnostics and resolve ApplePMGR imports first')
    if args.ufs_root and (plan['stubbed'].get('com.apple.driver.ApplePMGR') or not args.data_ramdisk):
        raise SystemExit('Root requires a linked peridot power provider and --data-ramdisk')
delay = args.cpu_init
if args.timer and delay not in (None, 3):
    parser.error('use a short checkpoint delay with the timer')
if args.checkpoint and not delay:
    parser.error('--checkpoint requires --cpu-init DELAY')
symbol = args.checkpoint or 'cpu_data_init'
caller = 'kernel_bootstrap' if symbol in bootstrap else 'arm_init'
if symbol in thread:
    caller = 'kernel_bootstrap_thread'
elif symbol in bsd:
    caller = 'bsd_init'
elif symbol in cpu_calls:
    if not args.fileset:
        parser.error(f'{symbol} requires --fileset')
    caller = cpu_calls[symbol][0]
elif symbol == 'unmappedPanic':
    if not args.fileset:
        parser.error('unmappedPanic requires --fileset')
    caller = 'unixnu_fileset_unmapped'
elif symbol == 'trustFirstPanic':
    caller = 'trust_cache_runtime_init'
elif symbol in dt_calls:
    caller = '_Z17IODeviceTreeAllocPv'
elif symbol == 'deviceTreeAlloc':
    caller = '_ZN22IOPlatformExpertDevice4initEPv'
elif symbol == 'matchingWorkLoop':
    caller = '_ZN22IOPlatformExpertDevice22startIOServiceMatchingEv'
elif symbol in iokit:
    caller = 'InitIOKit'
elif symbol == 'InitIOKit':
    caller = 'PE_init_iokit'
label = args.checkpoint or 'cpu-init'
out = artifacts / (f'{label}-{delay}s' if delay else 'entry-test')
if args.panic_screen:
    out = out.with_name(out.name + '-panic')
if args.panic_only:
    out = out.with_name(out.name + '-only')
if args.timer:
    out = out.with_name(out.name + '-timer')
if (args.watchdog_idle != WATCHDOG_IDLE_SECONDS
        or args.watchdog_max != WATCHDOG_MAX_SECONDS
        or args.watchdog_grace != WATCHDOG_RESET_GRACE_SECONDS):
    out = out.with_name(
        f'{out.name}-wd{args.watchdog_idle}-{args.watchdog_max}'
        f'-{args.watchdog_grace}'
    )
if args.ipsw_trust:
    out = out.with_name(out.name + '-trust')
if args.caller_shift is not None:
    out = out.with_name(f'{out.name}-bit{args.caller_shift}')
if args.ufs_inspect:
    out = out.with_name(out.name + '-ufs-inspect')
elif args.ufs_layout:
    out = out.with_name(out.name + '-ufs-layout')
elif args.ufs_windows:
    out = out.with_name(out.name + '-ufs-windows')
elif args.ufs_media or args.ufs_root:
    out = out.with_name(out.name + ('-ufs-media' if args.ufs_media else '-ufs-root'))
if args.pmgr_check:
    out = out.with_name(out.name + '-pmgr')
if args.data_ramdisk:
    out = out.with_name(out.name + '-data')
if args.gpu_addon:
    out = out.with_name(out.name + '-gpu')
if args.artifact_label:
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]*', args.artifact_label):
        parser.error('--artifact-label must use only letters, digits, dot, underscore and dash')
    out = out.with_name(out.name + '-' + args.artifact_label)
if args.reset_at_mmu_enable:
    out = out.with_name(out.name + '-mmu-reset')
if args.reset_at_arm_init:
    out = out.with_name(out.name + '-arm-init-reset')
if args.reset_before_platform_init:
    out = out.with_name(out.name + '-platform-init-reset')
if args.reset_symbol:
    out = out.with_name(out.name + '-rs-' + args.reset_symbol)
if args.data_ramdisk:
    data_uuid, data_size = inspect_data(args.data_ramdisk)
    header = (tree / 'build/xnu/owner-data-volume.h').read_text().splitlines()
    if (f'#define XNU_OWNER_DATA_VOLUME_UUID "{data_uuid}"' not in header or
            data_uuid.encode() + b'\0' not in collection.read_bytes()):
        raise SystemExit('Rebuild the kernel with the Data volume UUID ' + data_uuid)
    if args.pmgr_check and b'PERIDOT_DATA_UUID_READY' not in collection.read_bytes():
        raise SystemExit('Rebuild with the Data publication diagnostic')
out.mkdir(exist_ok=True)
auth_sha256 = (profile_override.get('payload', {}).get('system_volume_auth_sha256')
               or device_config['payload'].get('system_volume_auth_sha256'))
if not auth_sha256:
    raise SystemExit('board.toml [payload] must pin system_volume_auth_sha256')
base_kernel_args = [] if args.ufs_root else ['-v', 'serial=3']
board['payload'] = dict(volume='PERIDOT', size_mib=32, title='peridot XNU MMU test - reset 8s',
                        panic_screen=args.panic_screen,
                        timeout=5, kernel_args=base_kernel_args,
                        entry_probe_reset_delay=0 if args.panic_only else 8,
                        adt=board['payload']['adt'], dram_size=board['payload']['dram_size'],
                        text_fixups=board['payload'].get('text_fixups', []),
                        system_volume_auth_sha256=auth_sha256,
                        system_volume_auth_source=(profile_override.get('payload', {}).get('system_volume_auth_source')
                                                   or device_config['payload'].get('system_volume_auth_source')))
if device_config['payload'].get('pmgr_arg'):
    board['payload']['pmgr_arg'] = device_config['payload']['pmgr_arg']
if device_config['payload'].get('root_policies'):
    board['payload']['root_policies'] = device_config['payload']['root_policies']
if args.panic_only:
    # Skip the UEFI menu event loop entirely.  The peridot input path can
    # report phantom key events, which stops the countdown and leaves the
    # device looking frozen at the menu before DarwinBoot is entered.
    board['payload']['timeout'] = 0
if args.fileset:
    if symbol == 'unmappedPanic' and args.caller_shift is None and not args.panic_only:
        layout = plan['statistics']['segment_layout']['__DATA']
        board['payload']['caller_data'] = [layout[k] for k in ('old', 'new', 'size')]
        board['payload']['progress_grid'] = args.progress_grid
        board['payload']['no_display_grid'] = args.no_display_grid
        board['payload']['critical_exit_log'] = args.progress_grid and args.sheng_log
        board['payload']['reset_at_mmu_enable'] = args.reset_at_mmu_enable
        board['payload']['reset_at_arm_init'] = args.reset_at_arm_init
        board['payload']['reset_before_platform_init'] = args.reset_before_platform_init
        board['payload']['lock_grid'] = args.lock_grid
    # Fileset lockdown changes protection at subranges of early mappings.
    board['payload']['kernel_args'].append('use_contiguous_hint=0')
    if args.ufs_root:
        append_unique(
            board['payload']['kernel_args'],
            profile_override.get('payload', {}).get('kernel_args')
            or device_config['payload'].get('kernel_args', []),
        )
    raw_configured_size_mib = (
        profile_override.get('payload', {}).get('size_mib')
        or device_config.get('payload', {}).get('size_mib')
    )
    configured_size_mib = int(raw_configured_size_mib) if raw_configured_size_mib is not None else None
    board['payload'].update(
        size_mib=configured_size_mib if configured_size_mib is not None else 124,
        probe_symbols=str(probe_symbols),
        caller_shift=args.caller_shift,
    )
    if ufs_probe is not None:
        policies = tree / 'build/sheng-source-storage/root-policies.bin'
        policy_roots = (repo / 'scripts/policies', tree / 'scripts/policies',
                        repo.parent / 'UniXNU/scripts/policies')
        policy_root = next((root / policy_dir_name for root in policy_roots
                            if (root / policy_dir_name / 'OS/manifest.header.bin').is_file()), None)
        if policy_root is None:
            raise SystemExit(f'Missing policy headers for {policy_dir_name}')
        # Batch 2B: an App cryptex window adds one signed 544-byte header to the
        # same VROOTB01 bundle; two-window donors keep the exact same bytes.
        names = [name for name in ('OS', 'SystemOS', 'App')
                 if (policy_root / name / 'manifest.header.bin').is_file()]
        if names[:2] != ['OS', 'SystemOS']:
            raise SystemExit(f'Missing policy headers for {policy_dir_name}')
        headers = [(policy_root / name / 'manifest.header.bin').read_bytes() for name in names]
        cursor = 32 + 16 * len(names)
        table = b''.join(struct.pack('<QQ', cursor + 544 * index, 544)
                         for index in range(len(names)))
        expected = (struct.pack('<8sQQQ', b'VROOTB01', 1, len(names),
                                cursor + 544 * len(names)) + table + b''.join(headers))
        if policies.read_bytes() != expected:
            raise SystemExit(f'Unexpected {donor} root policy bundle')
        board['payload'].update(root_policies=str(policies))
        board['payload'].update(ufs_grid=args.ufs_inspect, layout_grid=args.ufs_layout)
        storage_arg = 'native-ufs-root=1' if args.ufs_root else f'native-ufs-probe={ufs_probe}'
        board['payload']['kernel_args'].extend(['native-source-storage=1', storage_arg])
        if args.pmgr_check:
            board['payload']['kernel_args'].append('peridot-pmgr-check=1')
        if args.data_ramdisk and args.pmgr_check:
            board['payload']['kernel_args'].append('peridot-data-check=1')
        if args.ufs_root:
            board['payload']['kernel_args'].append('sheng-pmgr=2')
            if args.sheng_log:
                board['payload']['kernel_args'].append('sheng-log=1')
                if args.sheng_log_sync:
                    board['payload']['kernel_args'].append(f'sheng-log-sync={int(args.sheng_log_sync)}')
                if args.sheng_autoreset:
                    board['payload']['kernel_args'].append(
                        f'sheng-autoreset={args.sheng_autoreset}'
                    )
            if args.sheng_diag:
                diag_args = [
                    'sheng-diag=1',
                    'log-sys=1',
                    f'sheng-diag-export={args.sheng_diag_export}',
                ]
                if args.sheng_diag_full:
                    diag_args.append('sheng-diag-full=1')
                if args.trace_sysctl:
                    diag_args.append('trace_sysctl=1')
                if args.legacy_display_scale:
                    diag_args.append('log-display=1')
                diag_args.append('boot-ui-focus=backboardd')
                if not args.no_ui_focus2:
                    diag_args.append('boot-ui-focus2=SpringBoard')
                if args.trace_role3:
                    diag_args.append(f'boot-ui-focus3={args.trace_role3}')
                if args.trace_role4:
                    diag_args.append(f'boot-ui-focus4={args.trace_role4}')
                board['payload']['kernel_args'].extend(diag_args)
            if args.legacy_display_scale:
                board['payload']['kernel_args'].extend([
                    'offline-legacy-register=1',
                    'offline-mobile-graphics-load=1',
                    'offline-legacy-gop=1',
                    'offline-legacy-pm=1',
                    'offline-legacy-phase=4',
                    f'offline-legacy-unit-scale={args.legacy_display_scale}',
                    'offline-legacy-validate=1',
                    'offline-legacy-transfer=1',
                    'offline-legacy-retire=1',
                    'offline-legacy-cpu-present=1',
                    'vsync=60',
                    'vsync-fixed=1',
                ])
            profile_file = PROFILE_DIRS[donor] / 'profile.toml'
            root_uuid = tomllib.loads(profile_file.read_text())['root']['os_volume_uuid']
            proof_roots = (repo / 'scripts/policies', tree / 'scripts/policies',
                           repo.parent / 'UniXNU/scripts/policies')
            proof = next((root / policy_dir_name / 'OS/verification.json' for root in proof_roots
                          if (root / policy_dir_name / 'OS/verification.json').is_file()), None)
            if proof is None or root_uuid != json.loads(proof.read_text())['volume_uuid']:
                raise SystemExit(f'{donor} OS policy does not match root UUID')
            board['payload']['adt']['root_match_volume_uuid'] = root_uuid
    if args.data_ramdisk:
        data_needed_mib = 112 + 4 * ((args.data_ramdisk.stat().st_size + 3999999) // 4000000)
        base_size_mib = configured_size_mib if configured_size_mib is not None else 124
        board['payload']['size_mib'] = max(base_size_mib, data_needed_mib)
    if args.gpu_addon:
        board['payload']['size_mib'] += 4
if delay:
    board['payload'].update(title=f'peridot XNU {symbol} - reset {delay}s',
                            entry_probe_reset_delay=delay, entry_probe_reset_after=iokit.get(symbol, '_' + symbol),
                            entry_probe_reset_in='_' + caller)
if symbol in cpu_calls:
    board['payload']['entry_probe_reset_after'] = cpu_calls[symbol][1]
if symbol == 'IOFindBSDRoot':
    if not args.fileset:
        parser.error('root discovery checkpoint requires a timed fileset probe')
    # This checkpoint reports entry before lookup, independent of the installed volumes.
    board['payload'].update(title='peridot before root lookup', entry_probe_reset_before=True)
if symbol in ('trustFirstPanic', 'unmappedPanic'):
    # Stop on the first fatal call. Never resume past a failed trust check.
    if not (args.timer or args.panic_only) or not args.ipsw_trust:
        parser.error('trustFirstPanic requires --timer or --panic-only and --ipsw-trust')
    if not args.panic_only:
        board['payload'].update(title=f'peridot {symbol} - reset', entry_probe_reset_after='_panic',
                                entry_probe_reset_before=True)
    else:
        board['payload'].update(title=f'peridot {symbol} - panic screen', entry_probe_reset_delay=0)
if args.reset_symbol:
    # Stage 4 reports whether one specific call returned.  It replaces the
    # fatal-diagnostic site, so the progress grid keeps reporting until then.
    board['payload'].update(
        title=f'peridot after {args.reset_symbol} in {args.reset_symbol_in}',
        entry_probe_reset_delay=delay,
        entry_probe_reset_after='_' + args.reset_symbol,
        entry_probe_reset_in='_' + args.reset_symbol_in,
        entry_probe_reset_before=False,
    )
if args.kernel_arg:
    board['payload']['kernel_args'].extend(args.kernel_arg)
if args.timer:
    board['payload'].update(
        timer_profile='peridot',
        timeout=3,
        watchdog_idle_seconds=args.watchdog_idle,
        watchdog_max_seconds=args.watchdog_max,
        watchdog_reset_grace_seconds=args.watchdog_grace,
    )
    if 'smp=1' not in board['payload']['kernel_args'] and not any(a.startswith('cpus=') for a in args.kernel_arg):
        board['payload']['kernel_args'].append('cpus=1')
    elif ('smp=1' in board['payload']['kernel_args']
          and not any(a.startswith(('cpumask=', 'cpus=')) for a in board['payload']['kernel_args'])):
        parser.error('timer SMP builds require an explicit cpumask= or cpus= kernel argument')
    if not delay:
        board['payload'].update(title='peridot CPU1 timer test 60s', entry_probe_reset_delay=35)
board['payload']['kernel_args'] = normalize_kernel_args(board['payload']['kernel_args'])
if 'smp=1' in board['payload']['kernel_args']:
    board['payload']['kernel_args'] = [a for a in board['payload']['kernel_args'] if a != 'cpus=1']
os.environ.pop('PYTHONOPTIMIZE', None)
os.environ['SOURCE_DATE_EPOCH'] = str(payload.EPOCH)
with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    config_path = tree / '.config'
    feed_path = (repo / 'feeds.toml').resolve()
    feed_sources = tomllib.loads(feed_path.read_text()).get('source', [])
    feed_root = feed_path.parent
    soc_roots = {
        source['name']: (feed_root / source['local']).resolve()
        for source in feed_sources
        if source.get('kind') == 'soc' and source.get('local')
    }
    arch_root = next(
        (p for p in (repo / 'profiles/arch/arm64e', tree / 'profiles/arch/arm64e',
                     repo.parent / 'UniXNU/profiles/arch/arm64e')
         if (p / 'profile.toml').is_file()),
        repo / 'profiles/arch/arm64e',
    )
    profile_roots = {'device': repo, 'arch': arch_root, 'os': PROFILE_DIRS[donor]}
    soc_root = soc_roots.get(device_config.get('board', {}).get('soc_source'))
    if soc_root is None or not (soc_root / 'dts').is_dir():
        raise SystemExit(f'SoC source missing for {device_config.get("board", {}).get("soc_source")!r}: {soc_root}')
    profile_roots['soc'] = soc_root
    ctx = SimpleNamespace(schema_version=2, device=repo, board=board, tree=tree, work=work,
                          config=parse_config(config_path.read_text()) if config_path.is_file() else {},
                          config_path=config_path, config_name='peridot_defconfig',
                          logs=work, uefi=uefi, args=SimpleNamespace(unique_chip_id='50455249444f5427',
                              data_ramdisk=str(args.data_ramdisk.resolve()) if args.data_ramdisk else None,
                              gpu_addon=str(args.gpu_addon.resolve()) if args.gpu_addon else None,
                              owner_trust_cache=str(args.owner_trust_cache.resolve()) if args.owner_trust_cache else None),
                          profile_roots=profile_roots)
    original_caches = []
    if args.ipsw_trust:
        for member in OFFICIAL_TRUST_MEMBERS[donor]:
            path = repo / 'out/ipsw/24A446' / member
            if not path.is_file():
                raise SystemExit('Missing IPSW trust cache: ' + member)
            if sha256_file(path) != board['ipsw']['sha256'][member]:
                raise SystemExit('Unexpected IPSW trust cache: ' + member)
            data = ipsw.im4p_payload(path.read_bytes())
            version, _, count = struct.unpack_from('<I16sI', data)
            if version != 2 or len(data) != 24 + 24 * count:
                raise SystemExit('Invalid v2 trust cache: ' + member)
            original_caches.append(data)
        trust = work / f'{donor}.trustcache'
        trust.write_bytes(struct.pack('<III', 2, 12, 12 + len(original_caches[0])) + b''.join(original_caches))
        official_trust_sha256 = sha256_file(trust)
        if args.owner_trust_cache:
            owner = args.owner_trust_cache.read_bytes()
            owner_count = struct.unpack_from('<I', owner)[0]
            if owner_count < 3 or owner_count > 128:
                raise SystemExit('Owner trust bundle has an invalid module count')
            owner_offsets = list(struct.unpack_from(f'<{owner_count}I', owner, 4)) + [len(owner)]
            header_size = 4 + 4 * owner_count
            if (owner_offsets[0] < header_size or owner_offsets != sorted(owner_offsets)
                    or any(owner_offsets[index] & 3 for index in range(owner_count))
                    or owner_offsets[-1] != len(owner)):
                raise SystemExit('Owner trust bundle has invalid module offsets')
            owner_modules = [owner[owner_offsets[index]:owner_offsets[index + 1]]
                             for index in range(owner_count)]
            if owner_modules[:2] != original_caches:
                raise SystemExit(f'Owner trust bundle does not preserve both pinned {donor} modules byte for byte')
            owner_hashes = []
            for index, module in enumerate(owner_modules[2:], 2):
                version, entries = struct.unpack_from('<I', module)[0], struct.unpack_from('<I', module, 20)[0]
                if version != 2 or len(module) != 24 + 24 * entries or not entries:
                    raise SystemExit(f'Owner trust module {index} is not a nonempty v2 module')
                hashes = [module[24 + 24 * entry:44 + 24 * entry] for entry in range(entries)]
                if hashes != sorted(set(hashes)):
                    raise SystemExit(f'Owner trust module {index} hashes are not strict and sorted')
                owner_hashes.extend(hashes)
            if len(owner_hashes) != len(set(owner_hashes)):
                raise SystemExit('Owner trust modules contain duplicate hashes')
            ctx.args.owner_trust_cache = str(args.owner_trust_cache.resolve())
            board['payload']['trust_cache_sha256'] = [sha256_file(args.owner_trust_cache)]
        else:
            ctx.args.trust_cache = str(trust)
            board['payload']['trust_cache_sha256'] = [official_trust_sha256]
    original = collection if args.fileset else kernel.stage_native(native, work / 'native.macho')
    cpu_owner = args.fileset and device_config['payload'].get('native_cpu_owner', False)
    if cpu_owner:
        original = stage_armcpu(collection, work / 'armcpu.macho')
    ramdisk = payload.build(ctx, original)
    info = json.loads(ramdisk.with_suffix('.json').read_text())
    if ufs_probe is not None:
        packed = subprocess.check_output(['mtype', '-i', ramdisk, '::/EFI/UniXNU/Payloads/kernel.macho.vroot'])
        if packed != expected:
            raise SystemExit('Root policy sidecar mismatch')
        info.update(ufs_probe=ufs_probe, ufs_grid=args.ufs_inspect, layout_grid=args.ufs_layout, root_policies_sha256=sha256_file(policies))
    clear_free_clusters(ramdisk)
    info['payload_sha256'] = sha256_file(ramdisk)
    menu = subprocess.check_output(['mtype', '-i', ramdisk, '::/EFI/UniXNU/unixnu.toml'])
    if b'default = "xnu"' not in menu or b'path = "Payloads/kernel.macho"' not in menu:
        raise SystemExit('Missing XNU menu entry')
    for name, digest in [('kernel.macho', 'payload_kernel_sha256'), ('kernel.macho.adt', 'adt_sha256')]:
        subprocess.run(['mcopy', '-i', ramdisk, '::/EFI/UniXNU/Payloads/' + name, work / name], check=True)
        if sha256_file(work / name) != info[digest]:
            raise SystemExit('FAT verification failed: ' + name)
    subprocess.run(['python3', tree / 'drivers/DarwinBoot/Test/test-kernel-parser.py', work / 'kernel.macho'], check=True)
    if args.data_ramdisk:
        adt = (work / 'kernel.macho.adt').read_bytes()
        seed = work / 'scratch-data.img'
        subprocess.run(['mcopy', '-i', ramdisk, '::/EFI/UniXNU/Payloads/scratch-data.img', seed], check=True)
        if (b'initrd = "Payloads/scratch-data.img"' not in menu or b'PackedRAMDisk\0' not in adt or
                b'ephemeral-storage\0' not in adt or sha256_file(seed) != info['data_ramdisk_sha256'] or
                inspect_data(seed) != (data_uuid, data_size)):
            raise SystemExit('Data ramdisk handoff mismatch')
        info.update(data_volume_uuid=data_uuid, data_logical_bytes=data_size, data_persistent=False)
    if args.ufs_root:
        if f'<key>UUID</key><string>{root_uuid}</string>'.encode() not in (work / 'kernel.macho.adt').read_bytes():
            raise SystemExit('Missing root match in packaged ADT')
        info['root_match_volume_uuid'] = root_uuid
    patch_log = (work / 'payload-patch.log').read_text()
    print(patch_log)
    if args.no_display_grid and 'NO_DISPLAY_GRID show_grid ' not in patch_log:
        raise SystemExit(f'Unverified --no-display-grid in {payload.__file__} using {tree / "scripts/patch-xnu-entry-probe.py"}')
    img = bootimg.build(ctx, uefi, fd, uefi / 'Resources/DTBs/peridot.dtb', ramdisk,
                        work / 'peridot-xnu-entry-ram-only.img')
    data = img.read_bytes()
    size, _, rdsize, address = struct.unpack_from('<4I', data, 8)
    page = struct.unpack_from('<I', data, 36)[0]
    start = page * (1 + (size + page - 1) // page)
    if address != 0xa8000000 or data[start:start+rdsize] != ramdisk.read_bytes():
        raise SystemExit('Ramdisk handoff mismatch')
    report = json.loads((work / 'boot.json').read_text())
    report['shim_fd_dtb_sha256'] = report.pop('kernel_sha256')
    report.update(info, image=img.name, device='peridot', mode='native-only',
                  reset_delay_seconds=board['payload']['entry_probe_reset_delay'],
                  secondary_timer_seconds=args.watchdog_idle if args.timer else None,
                  checkpoint=f'{caller}:after {symbol}' if delay else 'after MMU',
                  flash_supported=False, kernelcache_kexts_added=False, boot_verified=False)
    if args.fileset:
        report.update(
            mode='fileset-probe',
            kernelcache_kexts_added=True,
            source_sha256=plan['candidate_sha256'],
            kernel_loadable=gate['loadable'],
            kernel_runtime_qualified=gate['runtime_qualified'],
            kernel_mapping_complete=gate['mapping_complete'],
            kernel_candidate_written=gate['candidate_written'],
            kernel_allow_missing=gate['allow_missing'],
            kernel_missing_modules=gate['missing_modules'],
            kernel_missing_references=gate['missing_references'],
            kernel_stubbed_modules=gate['stubbed_modules'],
            kernel_stubbed_targets=gate['stubbed_targets'],
            kernel_stubbed_references=gate['stubbed_references'],
            experimental_unqualified=gate['experimental_unqualified'],
            unqualified_override=gate['unqualified_override'],
            build_gate_mode=gate['gate_mode'],
        )
        report['native_cpu_owner'] = cpu_owner
        report['iortc_timeout_seconds'] = 1
    if args.sheng_diag:
        report.update(
            persistent_diagnostics=True,
            sheng_diag_export_seconds=args.sheng_diag_export,
            trace_sysctl=args.trace_sysctl,
            sheng_diag_full=args.sheng_diag_full,
            sheng_diag_mode='full-vfs' if args.sheng_diag_full else 'ring-only',
            sheng_log_sync=args.sheng_log_sync,
            trace_roles=[
                'launchd',
                'backboardd',
                'SpringBoard',
                args.trace_role3,
                args.trace_role4,
            ],
        )
    elif args.sheng_log:
        report.update(sheng_log_sync=args.sheng_log_sync)
    if args.sheng_log:
        report.update(autoreset_metadata(args.sheng_autoreset))
    if args.owner_trust_cache:
        report.update(
            owner_trust_cache_sha256=sha256_file(args.owner_trust_cache),
            owner_trust_modules=owner_count,
            owner_trust_official_modules_unchanged=True,
        )
    if args.gpu_addon:
        report.update(
            gpu_addon_sha256=sha256_file(args.gpu_addon),
            gpu_addon_entries=struct.unpack_from('<I', args.gpu_addon.read_bytes(), 8)[0],
            gpu_addon_owner_trust_only=True,
        )
    report['legacy_display_scale'] = args.legacy_display_scale
    if symbol == 'IOFindBSDRoot':
        report.update(reset_delay_seconds=0, checkpoint='bsd_init:before IOFindBSDRoot')
    if symbol in ('trustFirstPanic', 'unmappedPanic'):
        report.update(reset_delay_seconds=0, checkpoint=f'{caller}:before panic #1')
    if args.caller_shift is not None:
        report.update(caller_shift=args.caller_shift, reset_delay_seconds=None)
    if board['payload'].get('caller_data'):
        report['progress_grid'] = args.progress_grid
        report['no_display_grid'] = args.no_display_grid
        report['lock_grid'] = args.lock_grid
        report.update(caller_grid=True, grid_version=3, reset_delay_seconds=60,
                      checkpoint='fatal diagnostics: unresolved LR, panic LR or saved exception PC',
                      native_exec_layout=plan['statistics']['segment_layout']['__TEXT_EXEC'])
        if args.progress_grid:
            report['checkpoint'] = 'BSD progress before calls and fatal diagnostics'
            report['native_sha256'] = plan['inputs']['native_sha256']
            watchdog = re.search(
                r'^progress watchdog (\d+)s idle (\d+)s absolute '
                r'(\d+)s reset grace$',
                patch_log,
                re.M,
            )
            if not (args.ufs_inspect or args.ufs_layout) and not watchdog:
                raise SystemExit('Missing progress watchdog limits in patch log')
            if watchdog:
                idle, maximum, grace = map(int, watchdog.groups())
                if (
                    idle != args.watchdog_idle
                    or maximum != args.watchdog_max
                    or grace != args.watchdog_grace
                ):
                    raise SystemExit(
                        f'Unexpected watchdog limits: idle={idle}, '
                        f'absolute={maximum}, grace={grace}'
                    )
                report.update(
                    watchdog_idle_seconds=idle,
                    watchdog_max_seconds=maximum,
                    watchdog_reset_grace_seconds=grace,
                    watchdog_progress_sources=['grid', 'syscall-return-heartbeat'],
                    watchdog_reset_reason_marker=True,
                    watchdog_reset_reasons={
                        'idle': f'{WATCHDOG_RESET_REASON_IDLE:#x}',
                        'absolute': f'{WATCHDOG_RESET_REASON_ABSOLUTE:#x}',
                        'owned_mutex': f'{WATCHDOG_RESET_REASON_OWNED_MUTEX:#x}',
                    },
                    watchdog_scratch_offsets=WATCHDOG_SCRATCH_OFFSETS,
                    reset_delay_seconds=None,
                )
            report['grid_events'] = dict(re.findall(r'^event (\d+) (\w+)', patch_log, re.M))
            report['syscall_grid'] = 'syscall result grid ' in patch_log
            if report['syscall_grid']:
                report.update(grid_version=4, syscall_filter=[92, 153, 244, 294, 414, 536])
                if len(report['grid_events']) != 14:
                    raise SystemExit('Incomplete combined event table')
            # Compact fatal-diagnostic builds may omit the progress/syscall
            # table to leave room for saved-state exception pages.
            if match := re.search(r'^initproc reason grid (0x[0-9a-f]+)', patch_log, re.M):
                report['init_reason_site'] = match[1]
            if match := re.search(r'^critical exit grid (0x[0-9a-f]+)', patch_log, re.M):
                report['critical_exit_site'] = match[1]
            if board['payload'].get('critical_exit_log'):
                wrapper = re.search(r'^critical exit log wrapper (0x[0-9a-f]+) flush (0x[0-9a-f]+)$', patch_log, re.M)
                installed = re.search(r'^critical exit log installed (0x[0-9a-f]+) grid (0x[0-9a-f]+)$', patch_log, re.M)
                if not wrapper or not installed or installed[1] != report.get('critical_exit_site'):
                    raise SystemExit('Critical exit log was requested but was not installed')
                report['critical_exit_log'] = {'site': installed[1], 'grid': installed[2],
                                               'wrapper': wrapper[1], 'flush': wrapper[2]}
            report['critical_exit_pid_format'] = (
                'critical exit pid format' in patch_log
            )
            if record := re.search(r'^user exception record (0x[0-9a-f]+)', patch_log, re.M):
                report['user_exception_site'] = record[1]
            if record := re.search(r'^user abort record (0x[0-9a-f]+)', patch_log, re.M):
                report['user_abort_site'] = record[1]
            report['signal_record_sites'] = {
                name.replace(' ', '_').lower(): value for name, value in re.findall(
                    r'^(ux abort SIGABRT|psignal SIGABRT) record (0x[0-9a-f]+)', patch_log, re.M)
            }
            if 'indexed user record v2' in patch_log:
                report['user_record_version'] = 2
            report['progress_sites'] = dict(re.findall(r'^progress (0x[0-9a-f]+) before (\w+)', patch_log, re.M))
    if args.reset_at_mmu_enable:
        report['checkpoint'] = 'PSCI reset immediately after MMU enable'
        report['reset_at_mmu_enable'] = True
    if args.reset_at_arm_init:
        report['checkpoint'] = 'PSCI reset at arm_init entry'
        report['reset_at_arm_init'] = True
    if args.reset_before_platform_init:
        report['checkpoint'] = 'PSCI reset before PE_init_platform'
        report['reset_before_platform_init'] = True
    if args.reset_symbol:
        report['checkpoint'] = f'{args.reset_symbol_in}:after {args.reset_symbol}'
        report['reset_symbol'] = args.reset_symbol
        report['reset_symbol_in'] = args.reset_symbol_in
    (out / img.name).write_bytes(data)
    (out / 'entry.json').write_text(json.dumps(report, indent=2) + '\n')
    print(report['image_sha256'], out / img.name)
