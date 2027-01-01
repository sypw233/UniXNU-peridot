#!/usr/bin/env python3
"""Stage the signed owner Wi-Fi supplicant service for the peridot GPU addon.

The supplicant is built from the pinned CM Ath11kWifi userspace with the iOS
arm64e SDK.  Before staging, this script reads the embedded Mach-O signature and
verifies the actual CodeDirectory identifier, CS flags, entitlements,
requirements and every signed page.  It does not trust a caller-supplied
identifier: the expected value is ``org.unixnu.wifi.supplicant`` and the
supplicant must be ad-hoc signed by Apple codesign on macOS with the
``com.apple.private.security.no-container`` entitlement and without the
linker-signed flag.  When ``/usr/bin/codesign`` is available (macOS), the
script also runs ``codesign --verify --strict`` and records its result.

Staged output:

  bin/unixnu-wpa_supplicant                 the signed binary (addon: wifi-bin/)
  etc/wifi/wpa_supplicant.conf              ap_scan=1; networks arrive over the control channel
  daemons/org.unixnu.wifi.supplicant.plist  the launchd job added to the shipped cache
  report.json                               CDHash, signature details, hashes and job identity

No firmware is staged: the board's driver reads the stock WCN6750 files from
the read-only modem partition (firmware/wcn6750/manifest.json).
"""
import argparse
import hashlib
import importlib.util
import json
import plistlib
import platform
import shutil
import struct
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_BINARY = ROOT.parent / 'UniXNU/drivers/Ath12kWifi/out/wpa-ios/bin/wpa_supplicant'
EXPECTED_IDENTIFIER = 'org.unixnu.wifi.supplicant'
NO_CONTAINER_ENTITLEMENT = 'com.apple.private.security.no-container'
APPLE_CODESIGN = Path('/usr/bin/codesign')
FLAG_NAMES = {
    0x1: 'valid',
    0x2: 'adhoc',
    0x100: 'hard',
    0x1000: 'restrict',
    0x2000: 'enforcement',
    0x4000: 'library-validation',
    0x10000: 'runtime',
    0x20000: 'linker-signed',
}


def load_icon_cache_module():
    spec = importlib.util.spec_from_file_location(
        'build_icon_service_cache', ROOT / 'scripts/build-icon-service-cache.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def flag_names(flags):
    return [name for bit, name in sorted(FLAG_NAMES.items()) if flags & bit]


def signature_details(path):
    """Parse and verify the embedded Mach-O signature without trusting reports."""
    data = path.read_bytes()
    if len(data) < 32:
        raise ValueError('not a Mach-O: ' + str(path))
    magic = struct.unpack_from('<I', data, 0)[0]
    if magic not in (0xfeedfacf, 0xfeedface):
        raise ValueError('not a Mach-O: ' + str(path))
    ncmds = struct.unpack_from('<I', data, 16)[0]
    offset, signature, sig_offset = 32, None, None
    for _ in range(ncmds):
        if offset + 8 > len(data):
            raise ValueError('truncated Mach-O load commands')
        command, size = struct.unpack_from('<II', data, offset)
        if size < 8:
            raise ValueError('invalid Mach-O load command size')
        if command == 0x1d:  # LC_CODE_SIGNATURE
            sig_offset, sig_size = struct.unpack_from('<II', data, offset + 8)
            signature = data[sig_offset:sig_offset + sig_size]
            break
        offset += size
    if not signature or sig_offset is None:
        raise ValueError('the supplicant carries no code signature')
    blob_magic, blob_length, count = struct.unpack_from('>III', signature, 0)
    if blob_magic != 0xfade0cc0 or blob_length > len(signature) or count > 64:
        raise ValueError('unexpected embedded signature container')
    signature = signature[:blob_length]
    blobs = {}
    for index in range(count):
        slot, slot_offset = struct.unpack_from('>II', signature, 12 + index * 8)
        if slot_offset < 12 + count * 8 or slot_offset + 8 > len(signature):
            raise ValueError('invalid signature blob range')
        magic_value, length = struct.unpack_from('>II', signature, slot_offset)
        if length < 8 or slot_offset + length > len(signature) or slot in blobs:
            raise ValueError('invalid signature blob length')
        blobs[slot] = signature[slot_offset:slot_offset + length]
    if 0 not in blobs:
        raise ValueError('no CodeDirectory blob in the signature')
    directory = blobs[0]
    (magic_value, size, version, flags, hashes, ident_offset, special,
     slots, limit) = struct.unpack_from('>9I', directory)
    if magic_value != 0xfade0c02 or size != len(directory) or version not in (
            0x20001, 0x20100, 0x20200, 0x20300, 0x20400, 0x20500, 0x20600):
        raise ValueError('unexpected CodeDirectory layout')
    if directory[36:40] != bytes([32, 2, 0, 12]):
        raise ValueError('require SHA256 4KiB signing pages in CodeDirectory')
    if limit != sig_offset or slots != (limit + 4095) // 4096:
        raise ValueError('signature does not cover the exact pre-signature image')
    if hashes + slots * 32 != size:
        raise ValueError('unexpected CodeDirectory hash table length')
    if hashes - special * 32 < 40 or not 40 <= ident_offset < hashes - special * 32:
        raise ValueError('invalid CodeDirectory identifier/special ranges')
    identifier = directory[ident_offset:hashes - special * 32].split(b'\0', 1)[0].decode('ascii')
    for index in range(slots):
        expected = directory[hashes + index * 32:hashes + (index + 1) * 32]
        chunk = data[index * 4096:min((index + 1) * 4096, limit)]
        if hashlib.sha256(chunk).digest() != expected:
            raise ValueError('signed page hash mismatch')
    for slot in range(1, special + 1):
        expected = directory[hashes - slot * 32:hashes - (slot - 1) * 32]
        observed = hashlib.sha256(blobs[slot]).digest() if slot in blobs else bytes(32)
        if expected != observed:
            raise ValueError('special slot hash mismatch')
    entitlements = None
    entitlements_blob_sha256 = None
    entitlements_no_container = False
    if 5 in blobs:
        blob = blobs[5]
        if len(blob) < 8 or struct.unpack_from('>I', blob, 0)[0] != 0xfade7171:
            raise ValueError('invalid entitlements XML blob')
        parsed = plistlib.loads(blob[8:])
        if not isinstance(parsed, dict):
            raise ValueError('entitlements blob is not a dictionary')
        entitlements = parsed
        entitlements_blob_sha256 = hashlib.sha256(blob).hexdigest()
        entitlements_no_container = parsed.get(NO_CONTAINER_ENTITLEMENT) is True
    requirements_present = 2 in blobs
    requirements_blob = blobs.get(2)
    requirements_magic = None
    requirements_bytes = 0
    requirements_sha256 = None
    if requirements_blob is not None:
        if len(requirements_blob) < 8:
            raise ValueError('truncated requirements blob')
        requirements_magic = struct.unpack_from('>I', requirements_blob, 0)[0]
        if requirements_magic not in (0xfade0c00, 0xfade0c01):
            raise ValueError('unexpected requirements blob magic')
        requirements_bytes = len(requirements_blob)
        requirements_sha256 = hashlib.sha256(requirements_blob).hexdigest()
    details = {
        'cdhash': hashlib.sha256(directory).digest()[:20].hex(),
        'identifier': identifier,
        'code_directory_version': f'0x{version:x}',
        'flags': f'0x{flags:x}',
        'flags_value': flags,
        'flags_names': flag_names(flags),
        'adhoc': bool(flags & 2),
        'linker_signed': bool(flags & 0x20000),
        'page_size': 4096,
        'page_hashes': slots,
        'page_hashes_verified': True,
        'special_slots': special,
        'entitlements_present': entitlements is not None,
        'entitlements': entitlements,
        'entitlements_no_container': entitlements_no_container,
        'entitlements_blob_sha256': entitlements_blob_sha256,
        'entitlements_der_present': 7 in blobs,
        'entitlements_der_sha256': hashlib.sha256(blobs[7]).hexdigest() if 7 in blobs else None,
        'requirements_present': requirements_present,
        'requirements_magic': f'0x{requirements_magic:x}' if requirements_magic else None,
        'requirements_bytes': requirements_bytes,
        'requirements_sha256': requirements_sha256,
        'signature_slots': [f'0x{slot:x}' for slot in sorted(blobs)],
    }
    # Keep the same CodeDirectory/CDHash contract as the launchd cache builder.
    verifier = load_icon_cache_module()
    if verifier.verify_signature(data[:limit], signature) != details['cdhash']:
        raise ValueError('CodeDirectory verification mismatch')
    return details


def embedded_cdhash(path):
    """Backward-compatible helper returning the verified CDHash hex."""
    return signature_details(path)['cdhash']


def run_apple_codesign(binary, explicit_tool=None):
    tool = Path(explicit_tool) if explicit_tool else APPLE_CODESIGN
    result = {
        'apple_codesign_verified': False,
        'codesign_tool': str(tool) if tool.exists() else None,
        'codesign_verify_rc': None,
        'codesign_verify_output': None,
        'codesign_display_output': None,
    }
    if not tool.is_file():
        return result
    verify = subprocess.run(
        [str(tool), '--verify', '--strict', '--verbose=4', str(binary)],
        text=True, capture_output=True, timeout=60)
    result['codesign_verify_rc'] = verify.returncode
    display = subprocess.run(
        [str(tool), '--display', '--verbose=4', '--entitlements', ':-', str(binary)],
        text=True, capture_output=True, timeout=60)
    binary_text = str(binary)
    safe_name = Path(binary).name
    result['codesign_verify_output'] = (verify.stdout + verify.stderr).strip().replace(binary_text, safe_name)
    result['codesign_display_output'] = (display.stdout + display.stderr).strip().replace(binary_text, safe_name)
    is_apple_tool = (platform.system() == 'Darwin' and str(tool) == '/usr/bin/codesign')
    display_text = result['codesign_display_output']
    matches = (
        'Identifier=' + EXPECTED_IDENTIFIER in display_text
        and 'Signature=adhoc' in display_text
        and NO_CONTAINER_ENTITLEMENT in display_text
        and 'linker-signed' not in display_text
    )
    result['apple_codesign_verified'] = bool(
        is_apple_tool and verify.returncode == 0 and display.returncode == 0 and matches)
    return result


def validate_signature(details):
    errors = []
    if details['identifier'] != EXPECTED_IDENTIFIER:
        errors.append('CodeDirectory identifier is ' + repr(details['identifier']) +
                      ', expected ' + repr(EXPECTED_IDENTIFIER))
    if not details['adhoc']:
        errors.append('CodeDirectory is not ad-hoc signed')
    if details['linker_signed']:
        errors.append('CodeDirectory is linker-signed (CS_LINKER_SIGNED); Apple codesign is required')
    if not details['entitlements_no_container']:
        errors.append('missing entitlement ' + NO_CONTAINER_ENTITLEMENT + '=true')
    if not details['requirements_present']:
        errors.append('missing requirements blob')
    if not details['page_hashes_verified']:
        errors.append('page hashes were not verified')
    if errors:
        raise SystemExit('invalid supplicant signature: ' + '; '.join(errors))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('target', choices=('ios27',))
    parser.add_argument('--binary', type=Path, default=DEFAULT_BINARY)
    parser.add_argument('--expect-cdhash', help='CDHash recorded by the build, checked against the file')
    parser.add_argument('--codesign', help='Apple codesign path; defaults to /usr/bin/codesign when present')
    parser.add_argument('--diagnostic-allow-non-apple-signer', action='store_true',
                        help='write a diagnostic report without Apple codesign verification; pack scripts reject it')
    args = parser.parse_args()

    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    (out / 'report.json').unlink(missing_ok=True)

    binary = args.binary.resolve()
    if not binary.is_file():
        raise SystemExit(f'signed supplicant missing: {binary}')
    details = signature_details(binary)
    validate_signature(details)
    if args.expect_cdhash and details['cdhash'] != args.expect_cdhash:
        raise SystemExit('supplicant CDHash differs from the expected build: ' + details['cdhash'])
    codesign = run_apple_codesign(binary, args.codesign)
    details.update(codesign)
    if not details['apple_codesign_verified'] and not args.diagnostic_allow_non_apple_signer:
        raise SystemExit(
            'supplicant must be verified by Apple /usr/bin/codesign on macOS '
            '(--verify --strict); use scripts/sign-wifi-supplicant-macos.sh first')

    for name in ('bin', 'etc/wifi', 'daemons'):
        (out / name).mkdir(parents=True, exist_ok=True)
    staged = out / 'bin/unixnu-wpa_supplicant'
    shutil.copy2(binary, staged)
    staged.chmod(0o755)
    (out / 'etc/wifi/wpa_supplicant.conf').write_text(
        '# Networks arrive from the native Wi-Fi control channel.\nap_scan=1\n')
    job = {
        'Label': EXPECTED_IDENTIFIER,
        'ProgramArguments': [
            '/usr/libexec/unixnu-wpa_supplicant', '-Dsheng', '-ien0',
            '-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf', '-q',
        ],
        'RunAtLoad': True,
        'KeepAlive': True,
        'ThrottleInterval': 3,
        'UserName': 'root',
        'Umask': 0o77,
        'ProcessType': 'Interactive',
        'StandardOutPath': '/var/log/unixnu-wifi.log',
        'StandardErrorPath': '/var/log/unixnu-wifi.log',
    }
    (out / 'daemons/org.unixnu.wifi.supplicant.plist').write_bytes(plistlib.dumps(job))
    files = [path for name in ('bin', 'etc/wifi', 'daemons')
             for path in sorted((out / name).rglob('*')) if path.is_file()]
    binary_bytes = binary.read_bytes()
    report = {
        'built': True,
        'target': args.target,
        'cdhash': details['cdhash'],
        'identifier': details['identifier'],
        'expected_identifier': EXPECTED_IDENTIFIER,
        'binary_name': binary.name,
        'source_sha256': hashlib.sha256(binary_bytes).hexdigest(),
        'bytes': staged.stat().st_size,
        'sha256': hashlib.sha256(staged.read_bytes()).hexdigest(),
        'signature': {
            'cdhash': details['cdhash'],
            'identifier': details['identifier'],
            'code_directory_version': details['code_directory_version'],
            'flags': details['flags'],
            'flags_names': details['flags_names'],
            'adhoc': details['adhoc'],
            'linker_signed': details['linker_signed'],
            'page_size': details['page_size'],
            'page_hashes': details['page_hashes'],
            'page_hashes_verified': details['page_hashes_verified'],
            'special_slots': details['special_slots'],
            'entitlements_present': details['entitlements_present'],
            'entitlements': details['entitlements'],
            'entitlements_no_container': details['entitlements_no_container'],
            'entitlements_blob_sha256': details['entitlements_blob_sha256'],
            'entitlements_der_present': details['entitlements_der_present'],
            'entitlements_der_sha256': details['entitlements_der_sha256'],
            'requirements_present': details['requirements_present'],
            'requirements_magic': details['requirements_magic'],
            'requirements_bytes': details['requirements_bytes'],
            'requirements_sha256': details['requirements_sha256'],
            'signature_slots': details['signature_slots'],
            'apple_codesign_verified': details['apple_codesign_verified'],
            'codesign_tool': details['codesign_tool'],
            'codesign_verify_rc': details['codesign_verify_rc'],
            'codesign_verify_output': details['codesign_verify_output'],
            'codesign_display_output': details['codesign_display_output'],
        },
        'apple_codesign_verified': details['apple_codesign_verified'],
        'firmware_staged': False,
        'launch_method': 'launchd owner job from merged xpc cache',
        'embedded_signature_pages_verified': True,
        'signature_verification': (
            'embedded CodeDirectory verification and Apple codesign --verify --strict'
            if details['apple_codesign_verified'] else
            'embedded CodeDirectory verification; Apple codesign not verified'),
        'firmware_source': 'stock modem partition (firmware/wcn6750/manifest.json)',
        'hardware_verified': False,
        'files': {path.relative_to(out).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
                  for path in files},
    }
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'staged signed native Wi-Fi service: {out}; CDHash {details["cdhash"]}')


if __name__ == '__main__':
    main()
