#!/usr/bin/env python3
"""Create a volatile Data disk for peridot in a disposable, networkless Linux VM."""
import argparse
import hashlib
import io
import json
import os
import plistlib
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import tomllib
import uuid

import pyfsapfs

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'drivers/DarwinBoot/Test'))
import packed_ramdisk


def contents(volume, path):
    def walk(directory, prefix):
        for entry in directory.sub_file_entries:
            if entry.name in ('', '.', '..') or '/' in entry.name:
                raise ValueError('invalid directory entry')
            name = prefix + entry.name
            if name == 'staged_system_apps':
                continue
            mode = entry.file_mode
            if stat.S_ISDIR(mode):
                data = None
            elif stat.S_ISLNK(mode):
                data = entry.symbolic_link_target
            elif stat.S_ISREG(mode):
                try:
                    data = entry.read(entry.size) if entry.size else b''
                except OSError:
                    # Older libfsapfs cannot decode decmpfs type 9 (inline raw).
                    attr = entry.get_extended_attribute_by_name('com.apple.decmpfs')
                    blob = attr.read_buffer_at_offset(attr.size, 0) if attr else b''
                    if not blob.startswith(struct.pack('<4sIQB', b'fpmc', 9, entry.size, 0xcc)):
                        raise ValueError(f'{name}: unexpected decmpfs header {blob[:17].hex()}, {entry.size}')
                    data = blob[17:]
                if len(data) != entry.size:
                    raise ValueError(f'short read: {name}')
            else:
                raise ValueError(f'unexpected type: {name}')
            yield name, (mode, entry.owner_identifier, entry.group_identifier, data)
            if stat.S_ISDIR(mode):
                yield from walk(entry, name + '/')
    return dict(walk(volume.get_file_entry_by_path(path), ''))


SYSTEM_GROUP_IDS = (
    'systemgroup.com.apple.DeviceActivity',
    'systemgroup.com.apple.ReportMemoryException',
    'systemgroup.com.apple.accessorysetupkit',
    'systemgroup.com.apple.appstored',
    'systemgroup.com.apple.cfpreferences.managed',
    'systemgroup.com.apple.configurationprofiles',
    'systemgroup.com.apple.coreanalytics',
    'systemgroup.com.apple.geod',
    'systemgroup.com.apple.icloud.findmydevice.managed',
    'systemgroup.com.apple.icloud.ifccd',
    'systemgroup.com.apple.icloud.searchpartyd.sharedsettings',
    'systemgroup.com.apple.installcoordinationd',
    'systemgroup.com.apple.lsd.iconscache',
    'systemgroup.com.apple.managedsettings',
    'systemgroup.com.apple.mobileactivationd',
    'systemgroup.com.apple.mobilegestaltcache',
    'systemgroup.com.apple.mobiletimerd',
    'systemgroup.com.apple.nsurlstoragedresources',
    'systemgroup.com.apple.osanalytics',
    'systemgroup.com.apple.sharedpclogging',
)


def add_container_skeleton(records):
    """Create the first-boot container parents and system-group paths.

    The OS volume carries no /private/var/containers tree.  On a restored
    device these directories come from the first-boot migration; the skip-setup
    seed marks migration as done, so without this skeleton libsystem_secinit
    reports "no system group container path found" and launchd lets daemons
    start with sandbox profiles that lack their shared group paths.
    """
    directory = stat.S_IFDIR | 0o755
    for name in (
        'containers/Data/Application',
        'containers/Bundle/Application',
        'containers/Shared/AppGroup',
    ):
        records.setdefault(name, (directory, 0, 0, None))
    for group in SYSTEM_GROUP_IDS:
        base = f'containers/Shared/SystemGroup/{group}'
        suffixes = ['', '/Library', '/Library/Caches', '/Library/Preferences']
        if group == 'systemgroup.com.apple.mobileactivationd':
            suffixes += ['/Library/ucrt', '/Library/dcrt', '/Library/internal']
        for suffix in suffixes:
            records.setdefault(f'{base}{suffix}', (directory, 501, 501, None))


def add_skip_setup_preferences(records, build, no_auto_dim):
    """Add the bounded first-boot preferences used by mature ports."""
    directory = stat.S_IFDIR | 0o755
    for name, uid in (
        ('mobile', 501),
        ('mobile/Library', 501),
        ('mobile/Library/Preferences', 501),
    ):
        records.setdefault(name, (directory, uid, uid, None))

    def add_plist(name, values):
        records[f'mobile/Library/Preferences/{name}.plist'] = (
            stat.S_IFREG | 0o600,
            501,
            501,
            plistlib.dumps(values, fmt=plistlib.FMT_BINARY, sort_keys=True),
        )

    add_plist('com.apple.migration', {
        'LastSystemVersion': build,
        'DMUserDataDisposition': {
            'SyntheticDidUpgrade': False,
            'buildVersion': build,
        },
    })
    springboard = {
        'BKNoWatchdogs': True,
        'FBLaunchWatchdogExceptions': {'com.apple.purplebuddy': 100.0},
        'MCForceShowCloudConfigurationUI': False,
    }
    if no_auto_dim:
        springboard.update({
            'SBDisableAutoDim': True,
            'SBDontDimOrLockOnAC': True,
            'SBDisableIdleSleep': True,
        })
    add_plist('com.apple.springboard', springboard)
    add_plist('com.apple.purplebuddy', {
        'SetupDone': True,
        'SetupFinishedAllSteps': True,
        'SetupVersion': 11,
        'daemonizeNeedsToRun': False,
    })
    add_plist('com.apple.purplebuddy.notbackedup', {
        key: False for key in (
            'ShouldRunDiagnosticsMiniBuddy',
            'ShouldRunHSA2MiniBuddy',
            'ShouldRunKeychainSyncMiniBuddy',
            'ShouldRunMesaMiniBuddy',
            'ShouldRunPaymentMiniBuddy',
            'ShouldRunStandardMiniBuddy',
            'SilentICDPUpgrade',
        )
    })
    add_plist('com.apple.managedconfiguration.notbackedup', {
        'LockdownActivationIndicatesCloudConfigurationAvailable': False,
    })


def prepare(source, archive, skip_setup=False, no_auto_dim=False, build='24A446',
            profile_path=None, expected_bytes=9512681472):
    if source.stat().st_size != expected_bytes:
        raise ValueError('Expected the full expanded OS image, not the UDIF cache')
    profile_path = profile_path or ROOT / 'profiles/os/ios-27.0.1-24A446/profile.toml'
    profile = tomllib.loads(Path(profile_path).read_text())
    disk = pyfsapfs.open(str(source))
    volume = disk.get_volume(0)
    if (volume.identifier.upper() != profile['root']['os_volume_uuid'] or
            not volume.get_file_entry_by_path('/sbin/launchd')):
        raise ValueError(f"expected the 24A446 OS volume from {profile_path}")
    records = contents(volume, '/private/var')
    for name in ('keybags', 'mobile/tmp', 'tmp', 'run', 'containers', 'containers/Bundle',
                 'containers/Data', 'containers/Data/System', 'containers/Shared',
                 'containers/Shared/SystemGroup', 'containers/Temp'):
        uid = 501 if name == 'mobile/tmp' else 0
        records.setdefault(name, (stat.S_IFDIR | 0o755, uid, uid, None))
        if not stat.S_ISDIR(records[name][0]):
            raise ValueError(f'expected directory: {name}')
    add_container_skeleton(records)
    if skip_setup:
        add_skip_setup_preferences(records, build, no_auto_dim)
    with tarfile.open(archive, 'w') as tar:
        for name, (mode, uid, gid, data) in sorted(records.items()):
            item = tarfile.TarInfo(name)
            item.mode, item.uid, item.gid = stat.S_IMODE(mode), uid, gid
            if stat.S_ISDIR(mode):
                item.type = tarfile.DIRTYPE
            elif stat.S_ISLNK(mode):
                item.type, item.linkname = tarfile.SYMTYPE, data
            else:
                item.size = len(data)
            tar.addfile(item, io.BytesIO(data) if item.isreg() else None)
    return records


INIT = '''#!/bin/busybox sh
set -eu
/bin/busybox --install -s /bin
export PATH=/bin
trap 'poweroff -f' EXIT
mount -t devtmpfs devtmpfs /dev
mount -t proc proc /proc
mount -t sysfs sysfs /sys
insmod /libcrc32c.ko
insmod /apfs.ko
mount -t apfs -o readwrite /dev/vda /data
tar -xpf /var.tar -C /data
sync
umount /data
echo PERIDOT_DATA_UNMOUNTED
'''


def populate(tools, work, raw):
    vm = tools / 'vm'
    libs = vm / 'usr/lib/x86_64-linux-gnu'
    env = dict(os.environ, LD_LIBRARY_PATH=str(libs), QEMU_MODULE_DIR=str(libs / 'qemu'))
    root = work / 'initrd'
    for name in ('dev', 'proc', 'sys', 'bin', 'data'):
        (root / name).mkdir()
    shutil.copy2(vm / 'usr/bin/busybox', root / 'bin/busybox')
    shutil.copy2(vm / 'apfs-current/apfs.ko', root / 'apfs.ko')
    subprocess.run([vm / 'usr/bin/zstd', '-d', next(vm.glob('lib/modules/*/kernel/lib/libcrc32c.ko.zst')),
                    '-o', root / 'libcrc32c.ko'], check=True, env=env)
    (root / 'init').write_text(INIT)
    (root / 'init').chmod(0o755)
    with (work / 'initrd.cpio').open('wb') as target:
        files = '\n'.join(str(p.relative_to(root)) for p in sorted(root.rglob('*'))) + '\n'
        subprocess.run([tools.parent / 'host/usr/bin/cpio', '-oH', 'newc'], input=files.encode(),
                       cwd=root, stdout=target, check=True)
    cmd = [vm / 'usr/bin/qemu-system-x86_64', '-accel', 'tcg', '-cpu', 'max', '-m', '384',
           '-nodefaults', '-no-reboot', '-display', 'none', '-serial', 'stdio', '-nic', 'none',
           '-L', vm / 'usr/share/qemu', '-bios', vm / 'usr/share/seabios/bios-256k.bin',
           '-kernel', vm / 'boot/vmlinuz-6.8.0-31-generic', '-initrd', work / 'initrd.cpio',
           '-append', 'console=ttyS0 quiet oops=panic panic=1', '-drive', f'file={raw},format=raw,if=virtio']
    log = subprocess.check_output(cmd, timeout=100, env=env)
    print(log.decode(errors='replace'))
    if b'PERIDOT_DATA_UNMOUNTED' not in log:
        raise ValueError('Data population failed')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('os', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--tools', type=Path, default=Path.home() / '.cache/peridot27/apfs-tools')
    parser.add_argument('--skip-setup', action='store_true',
                        help='mark Setup complete and seed SpringBoard preferences')
    parser.add_argument('--no-auto-dim', action='store_true',
                        help='keep the display awake while SpringBoard is being brought up')
    parser.add_argument('--build', default='24A446',
                        help='LastSystemVersion written when --skip-setup is used')
    parser.add_argument('--volume-uuid',
                        help='preserve a specific Data volume UUID instead of generating one')
    parser.add_argument('--os-profile', type=Path,
                        default=ROOT / 'profiles/os/ios-27.0.1-24A446/profile.toml',
                        help='OS profile whose root volume UUID must match the source image')
    parser.add_argument('--os-image-bytes', type=int, default=9512681472,
                        help='expected expanded OS image size in bytes')
    args = parser.parse_args()
    if args.output.exists():
        parser.error('Preserve the existing Data volume and its UUID')
    tools = args.tools.resolve()
    with tempfile.TemporaryDirectory(dir=tools) as tmp:
        work = Path(tmp)
        (work / 'initrd').mkdir()
        records = prepare(args.os, work / 'initrd/var.tar',
                          skip_setup=args.skip_setup,
                          no_auto_dim=args.no_auto_dim,
                          build=args.build,
                          profile_path=args.os_profile,
                          expected_bytes=args.os_image_bytes)
        print('Staged', len(records), 'entries', flush=True)
        raw = work / 'disk.raw'
        with raw.open('xb') as stream:
            stream.truncate(1024**3)
        identifier = str(uuid.UUID(args.volume_uuid)) if args.volume_uuid else str(uuid.uuid4())
        subprocess.run([tools / 'usr/sbin/mkapfs', '-s', '-L', 'Data', '-u', identifier, raw], check=True)
        populate(tools, work, raw)
        subprocess.run([tools / 'usr/sbin/apfsck', raw], check=True)
        disk = pyfsapfs.open(str(raw))
        volume = disk.get_volume(0)
        if volume.identifier.lower() != identifier or volume.name != 'Data':
            raise ValueError('Data volume identity mismatch')
        received = contents(volume, '/')
        if received != records:
            bad = [k for k in records.keys() | received.keys() if records.get(k) != received.get(k)]
            raise ValueError(f'APFS readback mismatch: {len(bad)} entries, e.g. {bad[:8]}')
        candidate = work / 'data.dbr'
        report = packed_ramdisk.pack(raw, candidate)
        report.update(volume_uuid=identifier.upper(), entries=len(records),
                      skip_setup=args.skip_setup,
                      no_auto_dim=args.no_auto_dim,
                      build=args.build if args.skip_setup else None,
                      source_archive_sha256=hashlib.sha256((work / 'initrd/var.tar').read_bytes()).hexdigest())
        args.output.parent.mkdir(exist_ok=True, parents=True)
        with args.output.open('xb') as dst, candidate.open('rb') as src:
            shutil.copyfileobj(src, dst)
        print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
