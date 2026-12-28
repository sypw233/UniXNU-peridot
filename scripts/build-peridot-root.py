"""Pack local donor images for offline inspection only. No device operations."""
import hashlib
import json
import os
from pathlib import Path
import tomllib
from types import SimpleNamespace

from unixnu import userdata

repo = Path(__file__).resolve().parents[1]
donor = os.environ.get('PERIDOT_DONOR', 'd17ap').strip().lower()
if donor == 'v57ap':
    profile_dir = repo / 'os-profiles/ios-27.0.1-24A446-v57ap'
    profile = profile_dir.name
    members = [('OS', '043-70219-666'), ('SystemOS', '043-69319-711')]
    policy_root = repo.parent / 'UniXNU/scripts/policies' / profile
else:
    donor = 'd17ap'
    profile = 'ios-27.0.1-24A446'
    profile_dir = repo / 'profiles/os' / profile
    members = [('OS', '043-69323-664'), ('SystemOS', '043-70208-711')]
    policy_root = repo / 'scripts/policies' / profile
root = tomllib.loads((profile_dir / 'profile.toml').read_text())['root']
out = repo / 'out'
objects, sources = [], []
for name, member in members:
    policy = policy_root / name
    proof = json.loads((policy / 'verification.json').read_text())
    manifest = out / f'{donor}-policies' / name / 'manifest.bin'
    if not manifest.is_file():
        manifest = out / 'd17-policies' / name / 'manifest.bin'
    data = manifest.read_bytes()
    if (not proof['real_c_signature_and_block_verification'] or
            proof['volume_uuid'] != root[name.lower() + '_volume_uuid'] or
            proof['image_sha256'] != root[name.lower() + '_image_sha256'] or
            proof['trusted_key_sha256'] != hashlib.sha256((policy / 'trusted-key.bin').read_bytes()).hexdigest() or
            data[:544] != (policy / 'manifest.header.bin').read_bytes() or
            data[56:88].hex() != proof['image_sha256'] or
            len(data) != 544 + 32 * proof['blocks_verified'] or
            hashlib.sha256(data[544:]).digest() != data[88:120]):
        raise SystemExit(f'{name}: policy mismatch')
    objects.append(f'{name}.vroot=out/{manifest.parent.parent.name}/{name}/manifest.bin')
    sources.append((name, out / 'ipsw/24A446' / (member + '.dmg')))
if Path.cwd() != repo:
    raise SystemExit('Run from the device repository')
ctx = SimpleNamespace(work=out / 'artifacts/host-only', args=SimpleNamespace(object=objects))
# Measured sda31 size in Linux 512-byte sectors on the test handset.
image = userdata.pack(ctx, sources, 476102616 * 512, 'local', host_only=True)
report = json.loads(image.with_suffix('.json').read_text())
for window in report['windows']:
    if window['sha256'] != root[window['name'].lower() + '_image_sha256']:
        raise SystemExit('Invalid root window ' + window['name'])
print('PASS: offline root windows', report['image_sha256'])
