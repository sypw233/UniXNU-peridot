#!/usr/bin/env python3
"""Pack a signed NativeAdrenoMetalV2 bundle into peridot's GPU addon and owner trust.

The addon is the NGPUADD2 blob consumed by build-peridot-entry.py --gpu-addon.
The owner trust bundle preserves both pinned official donor trust modules byte for byte
and appends one engineering module for the plugin and optional AIR worker.
"""
import argparse
import hashlib
import json
import plistlib
import re
import struct
import subprocess
import sys
import uuid
import zlib
from pathlib import Path

STEM = "NativeAdrenoMetalV2"
AIR_WORKER = "NativeAdrenoShaderCacheWorker"
OFFICIAL_TRUST_BY_DONOR = {
    "d17ap": (
        "043-69323-664.dmg.aea.trustcache",
        "043-70208-711.dmg.aea.trustcache",
    ),
    "v57ap": (
        "043-70219-666.dmg.aea.trustcache",
        "043-69319-711.dmg.aea.trustcache",
    ),
}
OFFICIAL_TRUST = OFFICIAL_TRUST_BY_DONOR["d17ap"]
PLUGIN_IDENTIFIER = "org.unixnu.NativeAdrenoMetalV2"
WORKER_IDENTIFIER = "org.unixnu.shader-cache.worker"


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def pad(data):
    return data + bytes(-len(data) % 8)


def pack_addon(files):
    body = b""
    for name, mode, data in files:
        encoded = name.encode() + b"\0"
        if len(encoded) > 160 or ".." in name.split("/") or name.startswith("/"):
            raise ValueError("bad addon path " + name)
        packed = zlib.compress(data, 9)
        body += struct.pack("<IIQQ", len(encoded), mode, len(data), len(packed))
        body += pad(encoded) + pad(packed)
    return b"NGPUADD2" + struct.pack("<IIQ", len(files), 0, 24 + len(body)) + body


def read_addon(data):
    if data[:8] != b"NGPUADD2":
        raise ValueError("not an NGPUADD2 addon")
    count, _, total = struct.unpack_from("<IIQ", data, 8)
    if total != len(data):
        raise ValueError("addon total length mismatch")
    offset = 24
    files = []
    for _ in range(count):
        name_len, mode, size, packed_size = struct.unpack_from("<IIQQ", data, offset)
        offset += 24
        name = data[offset : offset + name_len].rstrip(b"\0").decode()
        offset += (name_len + 7) & ~7
        packed = data[offset : offset + packed_size]
        offset += (packed_size + 7) & ~7
        content = zlib.decompress(packed)
        if len(content) != size:
            raise ValueError("addon file size mismatch: " + name)
        files.append((name, mode, content))
    if offset != len(data):
        raise ValueError("trailing bytes in addon")
    return files


def _der(data, at):
    tag = data[at]
    at += 1
    length = data[at]
    at += 1
    if length & 0x80:
        count = length & 0x7F
        length = int.from_bytes(data[at : at + count], "big")
        at += count
    return tag, at, length


def im4p_payload(data):
    tag, start, length = _der(data, 0)
    if tag != 0x30:
        raise ValueError("not an IM4P")
    at, items = start, []
    while at < start + length:
        _, body, size = _der(data, at)
        items.append(data[body : body + size])
        at = body + size
    if len(items) < 4 or items[0] != b"IM4P":
        raise ValueError("not an IM4P")
    return items[3]


def trust_modules(data):
    count = struct.unpack_from("<I", data)[0]
    offsets = list(struct.unpack_from(f"<{count}I", data, 4)) + [len(data)]
    return [data[offsets[index] : offsets[index + 1]] for index in range(count)]


def validate_trust_entries(module):
    version, _, entries = struct.unpack_from("<I16sI", module)
    if version != 2 or len(module) != 24 + 24 * entries or not entries:
        raise ValueError("not a nonempty version-2 trust module")
    result = []
    for index in range(entries):
        at = 24 + 24 * index
        result.append((module[at:at + 20], module[at + 20:at + 24]))
    hashes = [value[0] for value in result]
    if hashes != sorted(set(hashes)):
        raise ValueError("trust module hashes are not strictly sorted")
    return result


def validate_trust_module(module):
    return [value[0] for value in validate_trust_entries(module)]


def build_owner_trust_entries(official, entries, expected_count=2):
    if len(official) != expected_count:
        raise ValueError("expected both pinned official trust modules")
    for module in official:
        validate_trust_module(module)
    by_hash = {}
    for value, flags in entries:
        if len(value) != 20:
            raise ValueError("CDHash must be 20 bytes")
        if len(flags) != 4:
            raise ValueError("trust entry flags must be 4 bytes")
        flags = bytes(flags)
        if value in by_hash and by_hash[value] != flags:
            raise ValueError("conflicting trust flags for one CDHash")
        by_hash[value] = flags
    if not by_hash:
        raise ValueError("owner trust requires at least one CDHash")
    unique = sorted(by_hash.items())
    default_flags = bytes([2, 0, 0, 0])
    if all(flags == default_flags for _, flags in unique):
        seed = "org.unixnu.owner:" + "".join(value.hex() for value, _ in unique)
    else:
        seed = "org.unixnu.owner:" + "".join(value.hex() + flags.hex() for value, flags in unique)
    identifier = uuid.uuid5(uuid.NAMESPACE_URL, seed).bytes
    owner = struct.pack("<I16sI", 2, identifier, len(unique))
    owner += b"".join(value + flags for value, flags in unique)
    modules = [*official, owner]
    cursor = 4 + 4 * len(modules)
    offsets = []
    for module in modules:
        offsets.append(cursor)
        cursor += len(module)
    return struct.pack(f"<{len(modules) + 1}I", len(modules), *offsets) + b"".join(modules)


def build_owner_trust(official, hashes, expected_count=2):
    entries = [(bytes.fromhex(value), bytes([2, 0, 0, 0])) for value in hashes]
    return build_owner_trust_entries(official, entries, expected_count)


def ldid_detail(ldid, path):
    result = subprocess.run(
        [str(ldid), "-h", str(path)],
        check=True,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    return result.stdout


def sign_bundle(ldid, bundle, worker=None):
    executable = bundle / STEM
    if not executable.is_file():
        raise ValueError("missing bundle executable " + str(executable))
    subprocess.run(
        [
            str(ldid),
            "-Cadhoc",
            "-Hsha256",
            "-M",
            "-S",
            f"-I{PLUGIN_IDENTIFIER}",
            str(bundle),
        ],
        check=True,
    )
    # ldid's recursive bundle path writes CodeResources but drops CS_ADHOC.
    # Re-sign the main executable directly; CodeResources does not seal it.
    subprocess.run(
        [
            str(ldid),
            "-Cadhoc",
            "-Hsha256",
            "-M",
            "-S",
            f"-I{PLUGIN_IDENTIFIER}",
            str(executable),
        ],
        check=True,
    )
    detail = ldid_detail(ldid, executable)
    plugin_hash = re.search(r"^CDHash=([a-f0-9]{40})$", detail, re.M)
    if plugin_hash is None or "v=20400" not in detail or "flags=0x2(adhoc)" not in detail:
        raise ValueError("bundle lacks a 4 KiB adhoc signature")
    worker_hash = None
    if worker is not None:
        subprocess.run(
            [
                str(ldid),
                "-Cadhoc",
                "-Hsha256",
                "-M",
                "-S",
                f"-I{WORKER_IDENTIFIER}",
                str(worker),
            ],
            check=True,
        )
        detail = ldid_detail(ldid, worker)
        worker_hash = re.search(r"^CDHash=([a-f0-9]{40})$", detail, re.M)
        if worker_hash is None or "v=20400" not in detail or "flags=0x2(adhoc)" not in detail:
            raise ValueError("worker lacks a 4 KiB adhoc signature")
        worker_hash = worker_hash[1]
    return plugin_hash[1], worker_hash


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bundle", required=True, type=Path)
    parser.add_argument("--worker", type=Path)
    parser.add_argument("--ldid", default="ldid", type=Path)
    parser.add_argument("--sign", action="store_true", help="sign the bundle and worker with ldid")
    parser.add_argument("--source", type=Path, help="NativeMetal checkout for build provenance")
    parser.add_argument("--mesa-pin", type=Path)
    parser.add_argument("--output-dir", required=True, type=Path)
    parser.add_argument("--ipsw-dir", default=Path("out/ipsw/24A446"), type=Path)
    parser.add_argument("--status", default=Path("out/artifacts/driver-fileset/status.json"), type=Path)
    args = parser.parse_args()

    bundle = args.bundle.resolve()
    worker = args.worker.resolve() if args.worker else None
    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)

    if args.sign:
        info_path = bundle / "Info.plist"
        if not info_path.is_file():
            info_path.write_bytes(
                plistlib.dumps(
                    {
                        "CFBundleIdentifier": PLUGIN_IDENTIFIER,
                        "CFBundleExecutable": STEM,
                        "CFBundlePackageType": "BNDL",
                        "CFBundleVersion": "1",
                        "CFBundleShortVersionString": "1",
                        "MinimumOSVersion": "27.0",
                        "NSPrincipalClass": f"{STEM}Device",
                    }
                )
            )
        if args.source:
            pin_path = args.mesa_pin or args.source / "manifests/mesa_pin.json"
            pin = json.loads(pin_path.read_text())
            commit = subprocess.check_output(
                ["git", "-C", str(args.source), "rev-parse", "HEAD"], text=True
            ).strip()
            (bundle / "gpu-build.json").write_text(
                json.dumps(
                    {
                        "native_metal_commit": commit,
                        "mesa_commit": pin["mesa_commit"],
                        "mesa_tree": pin["mesa_tree"],
                        "chip_id": "0x43030b00",
                        "target": "arm64e-apple-ios27.0",
                        "header_sdk": "iPhoneOS27.2.sdk",
                        "link_sdk": "iPhoneOS27.2.sdk",
                        "rust_toolchain": "1.98.0",
                    },
                    indent=2,
                )
                + "\n"
            )
        plugin_hash, worker_hash = sign_bundle(args.ldid, bundle, worker)
    else:
        detail = ldid_detail(args.ldid, bundle / STEM)
        match = re.search(r"^CDHash=([a-f0-9]{40})$", detail, re.M)
        if match is None or "v=20400" not in detail or "flags=0x2(adhoc)" not in detail:
            raise ValueError("bundle is not signed with a 4 KiB adhoc signature")
        plugin_hash = match[1]
        worker_hash = None
        if worker is not None:
            detail = ldid_detail(args.ldid, worker)
            match = re.search(r"^CDHash=([a-f0-9]{40})$", detail, re.M)
            if match is None or "v=20400" not in detail or "flags=0x2(adhoc)" not in detail:
                raise ValueError("worker is not signed with a 4 KiB adhoc signature")
            worker_hash = match[1]

    info = plistlib.loads((bundle / "Info.plist").read_bytes())
    if info.get("CFBundleExecutable") != STEM or info.get("NSPrincipalClass") != f"{STEM}Device":
        raise ValueError("unexpected Metal discovery identifiers")

    files = [(f"addons/{STEM}.publish", 0o644, b"1\n")]
    if worker is not None:
        files.append((f"addons/{AIR_WORKER}", 0o755, worker.read_bytes()))
    for path in sorted(bundle.rglob("*")):
        if path.is_symlink():
            raise ValueError("symlinks are not supported in the addon: " + str(path))
        if path.is_file():
            mode = 0o755 if path == bundle / STEM else 0o644
            files.append(
                (
                    f"addons/{STEM}.bundle/{path.relative_to(bundle).as_posix()}",
                    mode,
                    path.read_bytes(),
                )
            )
    addon = pack_addon(files)
    if read_addon(addon) != files:
        raise ValueError("addon readback mismatch")
    (output / "gpuaddon.bin").write_bytes(addon)

    status = json.loads(args.status.read_text())
    expected = status["board"]["ipsw"]["sha256"]
    os_profile = status["board"].get("board", {}).get("os_profile", "")
    donor = "v57ap" if os_profile.endswith("-v57ap") else "d17ap"
    official_trust = OFFICIAL_TRUST_BY_DONOR[donor]
    official = []
    for name in official_trust:
        raw = (args.ipsw_dir / name).read_bytes()
        if sha256(raw) != expected[name]:
            raise ValueError("unexpected IPSW trust cache: " + name)
        official.append(im4p_payload(raw))
    hashes = [plugin_hash] + ([worker_hash] if worker_hash else [])
    owner_trust = build_owner_trust(official, hashes, len(official_trust))
    (output / "owner-trust.bundle").write_bytes(owner_trust)

    report = {
        "bundle": str(bundle),
        "plugin_cdhash": plugin_hash,
        "worker_cdhash": worker_hash,
        "addon_sha256": sha256(addon),
        "addon_bytes": len(addon),
        "addon_entries": len(files),
        "owner_trust_sha256": sha256(owner_trust),
        "owner_trust_modules": 3,
        "files": [
            {"name": name, "mode": oct(mode), "bytes": len(data)}
            for name, mode, data in files
        ],
    }
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
