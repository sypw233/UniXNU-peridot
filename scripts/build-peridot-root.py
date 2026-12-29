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
profile_data = tomllib.loads((profile_dir / 'profile.toml').read_text())
root = profile_data['root']
ipsw_sha256 = profile_data.get('ipsw', {}).get('sha256', {})
out = repo / 'out'
# Batch 2B: the App cryptex window joins the SHNGROOT image only when the host
# holds the pinned 043-69297-793 image, its App policy proof and the [root]
# app_volume_uuid/app_image_sha256 pins. Without them the image stays the
# two-window layout this script has always packed.
if (donor == 'v57ap' and root.get('app_volume_uuid') and root.get('app_image_sha256')
        and (out / 'ipsw/24A446/043-69297-793.dmg').is_file()
        and (policy_root / 'App/verification.json').is_file()):
    members.append(('App', '043-69297-793'))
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
# Batch 2B: the signed App trust cache travels as its own 4 KiB-aligned object,
# but only after it matches the [ipsw.sha256] pin in profile.toml; a missing or
# mismatched object aborts the pack instead of silently dropping the object the
# volume test expects. The kernel does not load this object directly (see the
# fail-closed contract in batch2b-owner-app-cryptex.draft.patch); it is reserved
# for a future loader that verifies the pinned bytes before use.
if any(name == 'App' for name, _ in members):
    trust = out / 'ipsw/24A446/043-69297-793.dmg.trustcache'
    if not trust.is_file():
        raise SystemExit(f'AppTrustCache: missing {trust}')
    pinned = ipsw_sha256.get(trust.name)
    if not pinned:
        raise SystemExit(f'AppTrustCache: no [ipsw.sha256] pin for {trust.name}')
    digest = hashlib.sha256(trust.read_bytes()).hexdigest()
    if digest != pinned:
        raise SystemExit(f'AppTrustCache: sha256 mismatch for {trust.name}: {digest} != {pinned}')
    objects.append(f'AppTrustCache=out/ipsw/24A446/{trust.name}')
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
