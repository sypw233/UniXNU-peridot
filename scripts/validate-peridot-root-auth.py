#!/usr/bin/env python3
"""Validate the pinned iOS 27 System Volume root-hash handoff in board.toml."""
import hashlib
import sys
import tomllib
from pathlib import Path


def main(path):
    board = tomllib.loads(Path(path).read_text())
    payload = board.get('payload', {})
    chosen = board.get('adt', {}).get('chosen', {}).get('bytes', {})
    value = chosen.get('system-volume-auth-blob')
    expected = payload.get('system_volume_auth_sha256')
    if not value or not expected:
        raise SystemExit('missing pinned system-volume-auth-blob or its SHA-256')
    try:
        blob = bytes.fromhex(value)
    except ValueError as exc:
        raise SystemExit('system-volume-auth-blob is not hexadecimal') from exc
    if len(blob) != 208 or blob[:16] != (2).to_bytes(4, 'little') + (0).to_bytes(4, 'little') + (1).to_bytes(4, 'little') + (32).to_bytes(4, 'little'):
        raise SystemExit('system-volume-auth-blob is not a 208-byte Apple root-hash payload')
    digest = hashlib.sha256(blob).hexdigest()
    if digest != expected:
        raise SystemExit('system-volume-auth-blob SHA-256 differs from the pinned IPSW input')
    print(f'Validated System Volume root-hash payload {digest}')


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit('usage: validate-peridot-root-auth.py BOARD.toml')
    main(sys.argv[1])
