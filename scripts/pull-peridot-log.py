#!/usr/bin/env python3
"""Fetch and decode the persistent peridot BootLog window from unixnu.

The layout follows the peridot installation report. NativeUfs reserves the
last 32 MiB of unixnu for BootLog and the 256 MiB immediately below it for
exported diagnostics. This script only reads those extents through a rooted
ADB shell (Android with su or recovery), stages one bounded chunk in the
phone's /tmp, then decodes it with the UniXNU-sheng reader.
"""

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import time


ROOT = Path(__file__).resolve().parents[1]
BLOCK = 4096
LOG_BLOCKS = 8192
EXPORT_BLOCKS = 65536
RESERVE_BLOCKS = 1024 * 256


def load_layout(path):
    plan = json.loads(path.read_text())
    layout = plan['layout']
    first, last = layout['unixnu_start'], layout['unixnu_end']
    if last < first:
        raise ValueError('unixnu has invalid GPT bounds')
    return {
        'first': first,
        'last': last,
        'blocks': last - first + 1,
        'userdata_first': layout['userdata_start'],
        'userdata_last': layout['userdata_end'],
    }


def validate_layout(layout, root_report):
    root = json.loads(root_report.read_text())
    image_blocks = (root['image_bytes'] + BLOCK - 1) // BLOCK
    partition = layout['blocks']
    log_first = partition - LOG_BLOCKS
    export_first = log_first - EXPORT_BLOCKS
    if layout['userdata_first'] <= layout['first'] <= layout['userdata_last']:
        raise ValueError('unixnu overlaps Android userdata')
    if RESERVE_BLOCKS < LOG_BLOCKS + EXPORT_BLOCKS:
        raise ValueError('BootLog reserve is smaller than the log and export regions')
    if partition - RESERVE_BLOCKS < image_blocks + 1024:
        raise ValueError('BootLog reserve overlaps the installed iOS root image')
    if export_first < image_blocks + 1024:
        raise ValueError('BootLog export window overlaps the installed iOS root image')
    return {
        'partition_blocks': partition,
        'root_image_blocks': image_blocks,
        'log_relative_lba': log_first,
        'log_absolute_lba': layout['first'] + log_first,
        'export_relative_lba': export_first,
        'export_absolute_lba': layout['first'] + export_first,
        'reserve_blocks': RESERVE_BLOCKS,
    }


def adb(serial, *args, check=True, binary=False, timeout=30):
    command = ['adb', '-s', serial, *args]
    result = subprocess.run(
        command,
        capture_output=True,
        check=False,
        timeout=timeout,
        creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0),
    )
    if check and result.returncode:
        raise RuntimeError(
            f"{' '.join(command)} failed ({result.returncode}): "
            f"{result.stderr.decode(errors='replace').strip()}"
        )
    return result.stdout if binary else result.stdout.decode(errors='replace')


def shell_command(su, command):
    if su:
        return ['shell', 'su', '-c', shlex.quote(command)]
    return ['shell', command]


def root_mode(serial):
    if adb(serial, 'shell', 'id -u', check=False).strip() == '0':
        return False
    if adb(serial, 'shell', 'su -c id -u', check=False).strip() == '0':
        return True
    raise SystemExit(
        'ADB shell is not root. Boot a rooted Android or recovery with ADB, '
        'then run this read-only puller again.'
    )


def device_size(serial, su, device):
    # /dev/block/by-name/* is a symlink on Android.  Toybox stat reports the
    # link length (16 bytes) or zero for a block device, so query the kernel's
    # block-device size instead.
    command = f'blockdev --getsize64 {shlex.quote(device)} 2>/dev/null'
    value = adb(serial, *shell_command(su, command), check=False).strip()
    return int(value) if value.isdigit() and int(value) > 0 else None


def copy_region(serial, su, device, skip, count, destination, remote):
    command = (
        f'dd if={shlex.quote(device)} of={shlex.quote(remote)} '
        f'bs={BLOCK} skip={skip} count={count} 2>/dev/null'
    )
    # A failed dd must stop here. A leftover file of the expected size cannot
    # establish that this attempt read fresh device contents.
    adb(serial, *shell_command(su, command), check=True)
    copied = adb(
        serial,
        *shell_command(su, f'stat -c %s {shlex.quote(remote)} 2>/dev/null'),
        check=False,
    ).strip()
    expected = count * BLOCK
    if copied != str(expected):
        raise RuntimeError(f'{remote} has {copied or "no"} bytes, expected {expected}')
    adb(serial, 'pull', remote, str(destination), check=True, timeout=90)
    adb(serial, *shell_command(su, f'rm -f {shlex.quote(remote)}'), check=False)
    if destination.stat().st_size != expected:
        raise RuntimeError(f'short host read: {destination.stat().st_size} of {expected} bytes')


def reader_module():
    path = ROOT / 'scripts/read-sheng-log.py'
    spec = importlib.util.spec_from_file_location('read_sheng_log', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--serial', default=os.environ.get('PERIDOT_SERIAL'))
    parser.add_argument('--out', type=Path)
    parser.add_argument('--device', default='/dev/block/by-name/unixnu')
    parser.add_argument('--layout', type=Path, default=ROOT / 'out/peridot-24g-live/plan.json')
    parser.add_argument('--root-report', type=Path,
                        default=ROOT / 'out/artifacts/host-only/userdata/userdata-root.json')
    args = parser.parse_args()
    if not args.serial:
        parser.error('--serial or PERIDOT_SERIAL is required')
    out = args.out or ROOT / 'out/logs/peridot' / time.strftime('%Y%m%d-%H%M%S')
    out.mkdir(parents=True, exist_ok=True)
    layout = load_layout(args.layout)
    checked = validate_layout(layout, args.root_report)
    su = root_mode(args.serial)
    size = device_size(args.serial, su, args.device)
    total_blocks = layout['blocks']
    if size is not None and size != total_blocks * BLOCK:
        if size % BLOCK == 0 and size >= total_blocks * BLOCK:
            print(f'note: {args.device} resized to {size} bytes ({size // BLOCK} blocks); using actual tail')
            total_blocks = size // BLOCK
        else:
            raise SystemExit(
                f'{args.device} is {size} bytes, expected {total_blocks * BLOCK}'
            )
    raw = out / 'window.bin'
    copy_region(
        args.serial, su, args.device,
        total_blocks - LOG_BLOCKS, LOG_BLOCKS,
        raw, '/tmp/peridot-log.bin',
    )
    reader = reader_module()
    window = raw.read_bytes()
    header = reader.header(window)
    recovered_header = False
    if header['magic'] != b'SHLOG001':
        header_block = reader.recover_header(window)
        if header_block is None:
            raise SystemExit(
                f"no BootLog header or recoverable slot chain in unixnu tail: "
                f"magic={header['magic']!r}; confirm the image ran with sheng-log=1"
            )
        recovered_header = True
        header = reader.header(header_block + window[reader.BLOCK:])
    run = reader.decode(window, out)
    for field_size, field_first, field_blocks, name in (
        ('diag_bytes', 'diag_first', 'diag_blocks', 'diag'),
        ('export_bytes', 'export_first', 'export_blocks', 'export'),
    ):
        size_bytes = header.get(field_size, 0)
        first = header.get(field_first, 0)
        below = header.get('export_below', 0)
        if not size_bytes or not below:
            continue
        blocks = (size_bytes + BLOCK - 1) // BLOCK
        if first + blocks > below:
            raise SystemExit(f'{name} export lies outside the reserved region')
        blob = out / f'{name}-region.bin'
        copy_region(
            args.serial, su, args.device,
            layout['blocks'] - LOG_BLOCKS - below + first, blocks,
            blob, f'/tmp/peridot-{name}.bin',
        )
        reader.unpack_export(blob.read_bytes()[:size_bytes], run, name)
        blob.unlink()
    record = {
        'serial': args.serial,
        'device': args.device,
        'layout': layout,
        'checked': checked,
        'window_sha256': hashlib.sha256(window).hexdigest(),
        'header': {
            key: value.hex() if isinstance(value, bytes) else value
            for key, value in header.items()
        },
        'recovered_header': recovered_header,
        'decoded': str(run),
    }
    (out / 'pull.json').write_text(json.dumps(record, indent=2) + '\n')
    recovery = ' recovered-header' if recovered_header else ''
    print(f'log={out} decoded={run}{recovery} first_lba={header["first_lba"]}')


if __name__ == '__main__':
    main()
