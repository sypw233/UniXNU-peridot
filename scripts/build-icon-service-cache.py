#!/usr/bin/env python3
"""Build the peridot OS launchd service cache with the icon-service environment.

Ported from Allenwdk/UniXNU-uke ``scripts/build-icon-service-cache.py`` (the
sheng/uke iOS 27 icon fix): the OS launchd cache (``/System/Library/xpc/launchd.plist``)
gets ``FORCE_SOFTWARE_RENDERER=1`` and ``CI_ENABLE_METAL_GPU=0`` on the
``com.apple.iconservices.iconservicesagent`` job and is re-signed with the
original detached signature's CodeDirectory layout as an owner-valid adhoc data
signature.  The kernel mounts the result read-only over ``/System/Library/xpc``
through ``native_gpu_addon_mount`` (zzy-native-gpu-addon-mount.patch stage 4)
and the CDHash is added to the owner trust cache.

Inputs are the original, unmodified ``launchd.plist`` and ``launchd.plist.sig``
from the 24A446 OS image; the cache is only merged in memory and re-signed, so
the source image is never modified.
"""
import argparse
import hashlib
import importlib.util
import json
import platform
import plistlib
import shutil
import struct
import tempfile
import tomllib
from pathlib import Path

LABEL = 'com.apple.iconservices.iconservicesagent'
POLICY = {LABEL: {'FORCE_SOFTWARE_RENDERER': '1', 'CI_ENABLE_METAL_GPU': '0'}}
SIGN_IDENTIFIER = 'org.unixnu.iconservices.launchd-cache'


def signature_blobs(signature):
    magic, size, count = struct.unpack_from('>III', signature)
    if magic != 0xfade0cc0 or size != len(signature) or count > 128:
        raise ValueError('invalid embedded signature container')
    blobs = {}
    for index in range(count):
        slot, offset = struct.unpack_from('>II', signature, 12 + index * 8)
        _, length = struct.unpack_from('>II', signature, offset)
        if offset < 12 + count * 8 or length < 8 or offset + length > size or slot in blobs:
            raise ValueError('invalid signature blob range')
        blobs[slot] = signature[offset:offset + length]
    return blobs


def verify_signature(data, signature):
    blobs = signature_blobs(signature)
    directory = blobs[0]
    magic, size, version, flags, hashes, identifier, special, slots, limit = struct.unpack_from('>9I', directory)
    # Apple codesign chooses older CodeDirectory versions for detached data;
    # the original OS template uses 0x20500. Their base hash fields are shared.
    if magic != 0xfade0c02 or size != len(directory) or version not in (
            0x20001, 0x20100, 0x20200, 0x20300, 0x20400, 0x20500, 0x20600):
        raise ValueError(f'unexpected CodeDirectory layout: magic={magic:x}, version={version:x}, size={size}/{len(directory)}')
    if directory[36:40] != bytes([32, 2, 0, 12]) or not flags & 2:
        raise ValueError('require ad-hoc SHA256 with 4KiB signing pages')
    if limit != len(data) or slots != (limit + 4095) // 4096 or hashes + slots * 32 != size:
        raise ValueError('signature does not cover the exact file length')
    if hashes - special * 32 < 40 or not 40 <= identifier < hashes - special * 32:
        raise ValueError('invalid CodeDirectory identifier/hash ranges')
    for index in range(slots):
        expected = directory[hashes + index * 32:hashes + (index + 1) * 32]
        if hashlib.sha256(data[index * 4096:(index + 1) * 4096]).digest() != expected:
            raise ValueError('signed page hash mismatch')
    for slot in range(1, special + 1):
        expected = directory[hashes - slot * 32:hashes - (slot - 1) * 32]
        observed = hashlib.sha256(blobs[slot]).digest() if slot in blobs else bytes(32)
        if expected != observed:
            raise ValueError('special slot hash mismatch')
    if 0x10001 in blobs:
        identification = blobs[0x10001][8:]
        if len(identification) != 20 or identification != hashlib.sha1(data).digest():
            raise ValueError('identification slot does not match the signed data')
    return hashlib.sha256(directory).digest()[:20].hex()


def sign_data(data, template, identifier):
    """Use the selected OS cache's CodeDirectory layout for an owner ad-hoc signature."""
    blobs = signature_blobs(template)
    original = blobs[0]
    _, _, version, flags, old_hashes, ident_offset, special, _, _ = struct.unpack_from('>9I', original)
    if version != 0x20500 or ident_offset != 96 or special != 2 or flags != 0x10002:
        raise ValueError('unsupported original detached data signature')
    if original[40:56] != bytes(16) or original[56:88] != bytes(32) or original[92:96] != bytes(4):
        raise ValueError('unexpected scatter/team/execseg/preencrypt fields in data signature')
    if original[88:92] == bytes(4):
        raise ValueError('original data signature lost its runtime field')
    # Keep the original header flags (CS_RUNTIME|CS_ADHOC), special-slot hashes
    # and runtime byte pattern exactly as Apple codesign wrote them.
    identifier = identifier.encode('ascii') + b'\0'
    special_hashes = original[old_hashes - special * 32:old_hashes]
    prefix = bytearray(original[:ident_offset] + identifier + special_hashes)
    slots = (len(data) + 4095) // 4096
    hashes = b''.join(hashlib.sha256(data[i:i + 4096]).digest() for i in range(0, len(data), 4096))
    struct.pack_into('>I', prefix, 4, len(prefix) + len(hashes))
    struct.pack_into('>I', prefix, 16, len(prefix))
    struct.pack_into('>II', prefix, 28, slots, len(data))
    directory = bytes(prefix) + hashes
    requirements = blobs[2]
    # Apple's detached launchd cache signature carries the two trailing wrapper
    # slots: 0x10000 (empty CMS signature) and 0x10001 (SHA-1 of the signed data,
    # the identification slot the Security framework checks for detached plists).
    empty_signature = struct.pack('>II', 0xfade0b01, 8)
    identification = struct.pack('>II', 0xfade0b01, 28) + hashlib.sha1(data).digest()
    members = [(0, directory), (2, requirements), (0x10000, empty_signature), (0x10001, identification)]
    header_size = 12 + 8 * len(members)
    offsets = []
    at = header_size
    for _, body in members:
        offsets.append(at)
        at += len(body)
    result = struct.pack('>III', 0xfade0cc0, at, len(members))
    result += b''.join(struct.pack('>II', slot, offset) for (slot, _), offset in zip(members, offsets))
    result += b''.join(body for _, body in members)
    verify_signature(data, result)
    return result


def expected_policy(device):
    """The policy is a constant; an explicit board table must agree when present."""
    try:
        board = tomllib.loads((device / 'board.toml').read_text())
    except (OSError, tomllib.TOMLDecodeError):
        return POLICY
    declared = board.get('payload', {}).get('runtime', {}).get('launchd_job_environment')
    if declared is not None and declared != POLICY:
        raise ValueError('unexpected icon service policy in board.toml: ' + repr(declared))
    return POLICY


def build(core, device, source, signature, destination, worker_plist=None, extra_plists=(), apple_cache=None):
    policy = expected_policy(device)
    original_data = source.read_bytes()
    template = signature.read_bytes()
    original_cdhash = verify_signature(original_data, template)
    original = plistlib.loads(original_data)
    if original['VersionNumber'] != 7:
        raise ValueError('require the selected iOS 27 launchd cache')
    keys = [key for key, job in original['LaunchDaemons'].items() if job.get('Label') == LABEL]
    if len(keys) != 1:
        raise ValueError('require exactly one original icon service job')
    owner_plists = ([worker_plist] if worker_plist is not None else []) + list(extra_plists)
    if len({path.name for path in owner_plists}) != len(owner_plists):
        raise ValueError('owner launchd plist names must be unique')
    expected_added = ['/System/Library/LaunchDaemons/' + path.name
                      for path in sorted(owner_plists, key=lambda item: item.name)]
    if owner_plists and apple_cache is None:
        if platform.system() != 'Darwin':
            raise ValueError(
                'owner Wi-Fi jobs require a macOS-built --apple-cache; plistlib/plutil shims are insufficient')
        # Darwin without --apple-cache is only an intermediate step for
        # build-wifi-launchd-cache-macos.py; the report marks it intermediate_only
        # and pack-icon-service-xpc.py rejects it until --apple-cache normalizes it.

    spec = importlib.util.spec_from_file_location('boot_runtime', Path(core) / 'scripts/build-boot-runtime.py')
    runtime = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(runtime)

    apple_report = None
    apple_report_sha256 = None
    apple_data = None
    apple_detached = None
    apple_report_path = None
    if apple_cache is not None:
        apple_cache = Path(apple_cache)
        report_path = apple_cache / 'cache-report.json'
        if not report_path.is_file():
            raise ValueError('Apple cache report missing: ' + str(report_path))
        apple_report_sha256 = hashlib.sha256(report_path.read_bytes()).hexdigest()
        apple_report = json.loads(report_path.read_text())
        apple_data = (apple_cache / 'launchd.plist').read_bytes()
        apple_detached = (apple_cache / 'launchd.plist.sig').read_bytes()
        if apple_data[:8] != b'bplist00':
            raise ValueError('Apple cache is not a binary1 plist')
        if (apple_report.get('serializer') != 'Apple /usr/bin/plutil binary1' or
                apple_report.get('apple_libxpc_verified') is not True or
                apple_report.get('apple_codesign_verified') is not True or
                apple_report.get('other_entries_unchanged') is not True or
                apple_report.get('original_sha256') != hashlib.sha256(original_data).hexdigest() or
                apple_report.get('output_sha256') != hashlib.sha256(apple_data).hexdigest() or
                apple_report.get('output_bytes') != len(apple_data) or
                apple_report.get('detached_signature_sha256') != hashlib.sha256(apple_detached).hexdigest() or
                apple_report.get('cdhash') != verify_signature(apple_data, apple_detached) or
                sorted(apple_report.get('added_jobs', [])) != expected_added):
            raise ValueError('Apple cache provenance, bytes or signature mismatch')
        apple_report_path = report_path

    destination.mkdir(parents=True, exist_ok=False)
    output = destination / 'launchd.plist'
    if apple_report is not None:
        output.write_bytes(apple_data)
        (destination / 'launchd.plist.sig').write_bytes(apple_detached)
        shutil.copy2(apple_report_path, destination / 'apple-cache-report.json')
    else:
        with tempfile.TemporaryDirectory() as td:
            daemons = Path(td)
            if owner_plists:
                daemons = Path(td) / 'daemons'
                daemons.mkdir()
                for path in owner_plists:
                    shutil.copy2(path, daemons / path.name)
            runtime.merge_launchd_cache(source, daemons, output, policy)

    merged = plistlib.loads(output.read_bytes())
    base_job = original['LaunchDaemons'][keys[0]]
    merged_job = merged['LaunchDaemons'][keys[0]]
    expected_env = dict(base_job.get('EnvironmentVariables', {}))
    expected_env.update(policy[LABEL])
    if merged_job.get('EnvironmentVariables') != expected_env:
        raise ValueError('merged icon service environment differs from the policy')
    added_keys = [key for key in merged['LaunchDaemons'] if key not in original['LaunchDaemons']]
    for path in sorted(owner_plists, key=lambda item: item.name):
        expected_key = '/System/Library/LaunchDaemons/' + path.name
        if merged['LaunchDaemons'][expected_key] != plistlib.loads(path.read_bytes()):
            raise ValueError('merged owner job differs from its plist: ' + path.name)
    if sorted(added_keys) != sorted(expected_added):
        raise ValueError('merged cache added unexpected owner jobs: ' + repr(added_keys))
    reverted = plistlib.loads(output.read_bytes())
    if 'EnvironmentVariables' in base_job:
        reverted['LaunchDaemons'][keys[0]]['EnvironmentVariables'] = dict(base_job['EnvironmentVariables'])
    else:
        reverted['LaunchDaemons'][keys[0]].pop('EnvironmentVariables', None)
    for key in added_keys:
        del reverted['LaunchDaemons'][key]
    if reverted != original:
        raise ValueError('cache changed outside the icon service environment and owner jobs')

    if apple_report is not None:
        signed = (destination / 'launchd.plist.sig').read_bytes()
    else:
        signed = sign_data(output.read_bytes(), template, SIGN_IDENTIFIER)
        (destination / 'launchd.plist.sig').write_bytes(signed)
    report = dict(
        original_sha256=hashlib.sha256(original_data).hexdigest(),
        original_cdhash=original_cdhash,
        output_sha256=hashlib.sha256(output.read_bytes()).hexdigest(),
        output_bytes=output.stat().st_size,
        cdhash=verify_signature(output.read_bytes(), signed),
        job=keys[0],
        environment=policy[LABEL],
        original_jobs=len(original['LaunchDaemons']),
        new_jobs=len(merged['LaunchDaemons']),
        added_jobs=added_keys,
        air_worker=worker_plist is not None,
        worker_plist=worker_plist.name if worker_plist is not None else None,
        extra_plists=[path.name for path in sorted(extra_plists, key=lambda item: item.name)],
        other_entries_unchanged=True,
        detached_signature_sha256=hashlib.sha256(signed).hexdigest(),
        serializer=(apple_report['serializer'] if apple_report is not None else
                    'host plutil shim; Apple libxpc consumer validation pending'),
        apple_libxpc_verified=bool(apple_report and apple_report.get('apple_libxpc_verified') is True),
        apple_codesign_verified=bool(apple_report and apple_report.get('apple_codesign_verified') is True),
        apple_cache_report_sha256=apple_report_sha256,
        intermediate_only=bool(apple_report is None and extra_plists),
        hardware_accepted=False,
    )
    (destination / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    return report


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--core', type=Path, required=True, help='merged UniXNU core root (for scripts/build-boot-runtime.py)')
    parser.add_argument('--device', type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument('--source', type=Path, required=True, help='original OS /System/Library/xpc/launchd.plist')
    parser.add_argument('--signature', type=Path, required=True, help='original launchd.plist.sig')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--worker-plist', type=Path,
                        help='owner launchd plist for org.unixnu.shader-cache.worker')
    parser.add_argument('--extra-plist', type=Path, action='append', default=[],
                        help='additional owner launchd plist to merge (e.g. Wi-Fi supplicant)')
    parser.add_argument('--apple-cache', type=Path,
                        help='verified macOS artifact (launchd.plist, launchd.plist.sig, cache-report.json)')
    args = parser.parse_args()
    print(json.dumps(build(args.core.resolve(), args.device.resolve(), args.source, args.signature,
                           args.output.resolve(), args.worker_plist.resolve() if args.worker_plist else None,
                           [path.resolve() for path in args.extra_plist],
                           args.apple_cache.resolve() if args.apple_cache else None), indent=2))