"""Peridot OS-donor selection for ABI fixtures and address-space assumptions.

The build entry point exports UNIXNU_OS_PROFILE for the selected OS profile.
Scripts use its IPSW device_class (d17ap or v57ap) to select the matching
fixtures; standalone runs may set PERIDOT_DONOR explicitly. The default stays
d17ap so rollback builds without an exported profile remain reproducible.
"""
from __future__ import annotations

import os
from pathlib import Path
import re

DEFAULT_DONOR = 'd17ap'

DONORS = {
    'd17ap': {
        'legacy_display': 'legacy-display-d17ap-24A446.json',
        'hid_device': 'hid-device-24A446-d17ap.json',
        'ioaccelerator': 'ioaccelerator-base-abi-d17ap-24A446.json',
        'kernel_address_min': 0xFFFFFFF000000000,
    },
    'v57ap': {
        'legacy_display': 'legacy-display-24A446-v57ap.json',
        'hid_device': 'hid-device-24A446-v57ap.json',
        'ioaccelerator': 'data/ioaccelerator-base-abi-24A446-v57ap.json',
        'kernel_address_min': 0xFFFFFE0000000000,
    },
}


def current_donor() -> str:
    """Return the donor named by the active OS profile, or an explicit override."""
    explicit = os.environ.get('PERIDOT_DONOR', '').strip().lower()
    if explicit:
        if explicit not in DONORS:
            raise SystemExit(f'Unsupported PERIDOT_DONOR={explicit!r}')
        return explicit
    profile = os.environ.get('UNIXNU_OS_PROFILE')
    if profile:
        path = Path(profile)
        if path.is_file():
            match = re.search(r'^\s*device_class\s*=\s*["\']([A-Za-z0-9_-]+)["\']',
                              path.read_text(errors='replace'), re.MULTILINE)
            if match and match.group(1) in DONORS:
                return match.group(1)
        name = path.parent.name
        for donor in DONORS:
            if name.endswith('-' + donor):
                return donor
    return DEFAULT_DONOR


def fixture_path(kind: str) -> Path:
    donor = current_donor()
    scripts = Path(__file__).resolve().parent
    return scripts / DONORS[donor][kind]


def kernel_address_min(donor: str | None = None) -> int:
    donor = donor or current_donor()
    return DONORS[donor]['kernel_address_min']