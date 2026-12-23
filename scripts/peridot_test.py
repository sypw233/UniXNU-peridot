"""Check one peridot bootloader. Only --boot SHA256 requests a temporary boot."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess

IMAGE = 'peridot-xnu-entry-ram-only.img'


class BootStatusLost(RuntimeError):
    """The full download was acknowledged but the boot response was lost."""


def run(*args):
    result = subprocess.run(
        ['fastboot', *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        errors='replace',
        timeout=120 if 'boot' in args else 10,
    )
    if 'boot' in args:
        sent = re.search(r"^Sending [^\n]*\bOKAY\b", result.stdout, re.M)
        after = result.stdout[sent.end():] if sent else ''
        if re.search(r'^Booting\s+FAILED \(Status read failed\b', after, re.M):
            raise BootStatusLost(result.stdout.strip())
        if not re.search(r'^Booting\s+OKAY\b', after, re.M):
            raise RuntimeError(result.stdout.strip() or 'No boot acknowledgement')
    if result.returncode or 'FAILED' in result.stdout:
        raise RuntimeError(result.stdout.strip() or 'fastboot failed')
    return result.stdout


def check(image, digest, execute=run):
    data = image.read_bytes()
    report = json.loads(image.with_name('entry.json').read_text())
    actual = hashlib.sha256(data).hexdigest()
    if (image.name != IMAGE or report['device'] != 'peridot' or report['mode'] != 'native-only'
            or report['flash_supported'] is not False or report['image_sha256'] != actual
            or report['image_bytes'] != len(data) or data[:8] != b'ANDROID!' or digest not in (None, actual)):
        raise ValueError('Wrong image or digest')
    print('SHA256', actual)
    devices = re.findall(r'^(\S+)\s+fastboot\s*$', execute('devices'), re.M)
    if len(devices) != 1:
        raise ValueError('Connect exactly one device in bootloader fastboot mode')
    target = ('-s', devices[0])

    def read(key):
        raw = execute(*target, 'getvar', key)
        values = re.findall(r'^(?:\(bootloader\)\s*)?' + re.escape(key) + r':\s*([^\s]+)[ \t]*$', raw, re.M)
        if len(values) != 1:
            raise ValueError('Unknown ' + key)
        print(key, values[0])
        return values[0]

    for key, allowed in [('product', ('peridot',)), ('is-userspace', ('no',)),
                         ('unlocked', ('yes',)), ('current-slot', ('a', 'b'))]:
        if read(key) not in allowed:
            raise ValueError('Check failed: ' + key)
    if int(read('max-download-size'), 0) < len(data):
        raise ValueError('Insufficient download space')
    if digest is None:
        print('Read-only checks passed. Temporary boot support remains unverified.')
    else:
        print(execute(*target, 'boot', str(image)))


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--boot', metavar='SHA256')
    args = cli.parse_args()
    base = Path(__file__).resolve().parent
    if not (base / IMAGE).is_file():
        base = base.parent / 'out/artifacts/entry-test'
    try:
        check(base / IMAGE, args.boot)
    except (ValueError, KeyError, RuntimeError, OSError, subprocess.TimeoutExpired) as error:
        raise SystemExit(f'STOP: {error}')
