#!/usr/bin/env python3
"""Patch same-length kernel boot-args inside a built peridot entry image.

The boot args live as one plain TOML string in the entry image payload, so
changing values that keep the same width (sheng-autoreset=200 -> 600, ...)
does not need a full build-peridot-entry.py repack: patch the string in place,
refresh entry.json metadata and the image SHA-256.  The kernel.macho and
everything else in the image stay untouched.
"""
import argparse
import hashlib
import json
import shutil
import sys
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('artifact_dir', type=Path)
    parser.add_argument('--set', dest='sets', action='append', default=[],
                        metavar='KEY=VALUE', help='new value; must have the same length as the old one')
    parser.add_argument('--copy-to', type=Path,
                        help='copy the artifact to this new directory and patch the copy')
    args = parser.parse_args()

    src = args.artifact_dir
    entry_path = src / 'entry.json'
    if not entry_path.is_file():
        raise SystemExit(f'no entry.json in {src}')
    entry = json.loads(entry_path.read_text(encoding='utf-8'))
    image_name = entry['image']
    if not (src / image_name).is_file():
        raise SystemExit(f'no {image_name} in {src}')

    dst = args.copy_to or src
    if dst != src:
        if dst.exists():
            raise SystemExit(f'{dst} already exists')
        dst.mkdir(parents=True)
        shutil.copy2(src / image_name, dst / image_name)
        shutil.copy2(entry_path, dst / 'entry.json')
    entry_path = dst / 'entry.json'
    image_path = dst / image_name

    old_text = entry['kernel_args']
    tokens = old_text.split(' ')
    for item in args.sets:
        key, sep, value = item.partition('=')
        if not sep or not key or not value:
            raise SystemExit(f'expected KEY=VALUE, got {item!r}')
        hits = [i for i, tok in enumerate(tokens) if tok.startswith(key + '=')]
        if len(hits) != 1:
            raise SystemExit(f'{key} must appear exactly once in kernel_args, found {len(hits)}')
        old = tokens[hits[0]]
        new = f'{key}={value}'
        if len(new) != len(old):
            raise SystemExit(f'same-length replacement required: {old} ({len(old)}) -> {new} ({len(new)})')
        tokens[hits[0]] = new
        print(f'{old} -> {new}')
    new_text = ' '.join(tokens)

    old_bytes = old_text.encode('ascii')
    new_bytes = new_text.encode('ascii')
    data = image_path.read_bytes()
    count = data.count(old_bytes)
    if count != 1:
        raise SystemExit(f'expected exactly one kernel_args string in the image, found {count}')
    data = data.replace(old_bytes, new_bytes)
    image_sha = hashlib.sha256(data).hexdigest()
    image_path.write_bytes(data)

    entry['kernel_args'] = new_text
    entry['image_sha256'] = image_sha
    values = dict(tok.split('=', 1) for tok in tokens if '=' in tok)
    if 'sheng-autoreset' in values:
        entry['sheng_autoreset_seconds'] = int(values['sheng-autoreset'])
        if 'sheng_autoreset_bootloader' in entry:
            entry['sheng_autoreset_bootloader'] = bool(entry['sheng_autoreset_seconds'])
    if 'sheng-diag-export' in values and 'sheng_diag_export_seconds' in entry:
        entry['sheng_diag_export_seconds'] = int(values['sheng-diag-export'])
    entry_path.write_text(json.dumps(entry, indent=2) + '\n', encoding='utf-8')
    print(f'{image_path} sha256={image_sha}')


if __name__ == '__main__':
    sys.exit(main())