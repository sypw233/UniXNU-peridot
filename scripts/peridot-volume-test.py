"""Validate the 24A446 volume bundle and stage it on the verified peridot split."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent / 'dual_sys'))
from partition import ADB, identity, snapshot, verify
from gpt import require

MIB = 1 << 20
ROOT = Path(__file__).resolve().parents[1] / 'out'
IMAGE = ROOT / 'artifacts/host-only/userdata/userdata-root.img'
PLAN = ROOT / 'peridot-24g-live/plan.json'
SHA = 'f9e509b37e5ab91286db521e372f9b03ffebe1089df1fd74ecc97e8718d89ae7'
NODE = '/dev/block/sda32'


def validate():
    report = json.loads(IMAGE.with_suffix('.json').read_text())
    size = IMAGE.stat().st_size
    require(size == report['image_bytes'], 'unexpected size')
    windows = [entry['name'] for entry in report['windows']]
    objects = [entry['name'] for entry in report['objects']]
    # Batch 2B may publish the App cryptex window plus its trust cache object.
    # The legacy two-window layout keeps its pinned size and digest.
    require(windows in (['OS', 'SystemOS'], ['OS', 'SystemOS', 'App']), 'unexpected windows')
    require(objects == [name + '.vroot' for name in windows] +
            (['AppTrustCache'] if 'App' in windows else []), 'unexpected objects')
    legacy = windows == ['OS', 'SystemOS']
    if legacy:
        require(size == 15647899648, 'unexpected size')
    names = windows + objects
    with IMAGE.open('rb') as f:
        header = f.read(4096)
        require(struct.unpack_from('<8sIIQ', header) == (b'SHNGROOT', 2, len(names), size)
                and hashlib.sha256(header[:4064]).digest() == header[4064:], 'bad manifest')
        entries = report['windows'] + report['objects']
        end = MIB
        for i, name in enumerate(names):
            label, start, length, block, flags, digest = struct.unpack_from('<32sQQII32s', header, 24 + 128*i)
            geometry = (512, 1) if i < len(windows) else (4096, 3)
            require(label.rstrip(b'\0') == name.encode() and start >= end and start % MIB == 0
                    and length and start + length <= size and (block, flags) == geometry
                    and entries[i] == dict(name=name, offset=start, size=length, sha256=digest.hex()), name)
            f.seek(start)
            if i < len(windows):
                # 24A446 ships bare APFS containers, not partitioned DMGs.
                magic, unit, blocks = struct.unpack_from('<4sIQ', f.read(48), 32)
                require(magic == b'NXSB' and unit == 4096 and unit * blocks == length,
                        'APFS geometry mismatch')
                f.seek(start)
            h = hashlib.sha256()
            remaining = length
            while remaining:
                data = f.read(min(remaining, 8*MIB))
                require(data, 'short read')
                h.update(data)
                remaining -= len(data)
            require(h.digest() == digest, 'bad digest: ' + name)
            print('Verified', name, length, flush=True)
            end = start + length
        f.seek(0)
        whole = hashlib.file_digest(f, 'sha256').hexdigest()
        require(whole == report['image_sha256'] and (not legacy or whole == SHA), 'bundle mismatch')
    return size


def check_target(adb):
    info = identity(adb)
    require(info['device'] == 'peridot' and info['raw'] == '/dev/block/sda31' and info['sector'] == 4096,
            'wrong board or geometry')
    gpt = snapshot(adb, info)
    verify(adb, argparse.Namespace(plan=PLAN), info, gpt)
    require([(e['index'], e['start'], e['end']) for e in gpt.entries if e['name'] == 'unixnu']
            == [(32, 55658240, 61949695)], 'wrong unixnu partition')
    require(adb.shell('readlink -f /dev/block/by-name/unixnu') == NODE, 'wrong node')
    adb.shell('test -z "$(ls /sys/class/block/sda32/holders)" && '
              'test "$(cat /sys/class/block/sda32/dev)" = 259:16 && '
              '! grep -q " 259:16 " /proc/self/mountinfo')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--install-new-unixnu', action='store_true')
    parser.add_argument('--serial', default=os.environ.get('PERIDOT_SERIAL'))
    args = parser.parse_args()
    size = validate()
    if not args.install_new_unixnu:
        return
    if not args.serial:
        parser.error('--serial or PERIDOT_SERIAL is required to install the volume')
    adb = ADB('adb', args.serial)
    check_target(adb)
    require(adb.read(NODE, 4096, 0, 1) == bytes(4096), 'first block is not empty')
    remote = adb.shell('mktemp /tmp/peridot-vol.XXXXXX')
    import re
    require(re.fullmatch(r'/tmp/peridot-vol\.[a-zA-Z0-9]+', remote), 'invalid RAM staging path')
    step = 256*MIB
    # Publish the first MiB, including the manifest, only after every extent reads back.
    with tempfile.TemporaryDirectory(dir=ROOT) as tmp, IMAGE.open('rb') as f:
        chunk = Path(tmp) / 'extent'
        for start in [*range(MIB, size, step), 0]:
            count = min(step, size-start) if start else MIB
            f.seek(start)
            data = f.read(count)
            require(len(data) == count, 'source truncated')
            digest = hashlib.sha256(data).hexdigest()
            chunk.write_bytes(data)
            del data
            adb.push(chunk, remote)
            off = start // MIB
            cmd = (f'set -e; test "$(readlink -f /dev/block/by-name/unixnu)" = {NODE}; '
                   f'test "$(blockdev --getsize64 {NODE})" = 25769803776; '
                   f'test "$(sha256sum {remote} | cut -d" " -f1)" = {digest}; '
                   f'dd if={remote} of={NODE} bs=1048576 seek={off} count={count//MIB} conv=notrunc 2>/dev/null; '
                   f'sync; dd if={NODE} bs=1048576 skip={off} count={count//MIB} 2>/dev/null | sha256sum')
            require(adb.shell(cmd).split()[0] == digest, 'readback failed')
            print(f'Verified MiB {off}..{off+count//MIB-1}', flush=True)
    adb.shell(f'rm {remote}')
    check_target(adb)
    print('Verified partition and all root image extents')


if __name__ == '__main__':
    main()
