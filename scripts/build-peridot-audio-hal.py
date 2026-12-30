#!/usr/bin/env python3
"""Build, sign, and pack the native 16 KiB PeridotAudio.driver CoreAudio HAL plug-in.

Compiles package/hal/PeridotAudioPlugIn.c against the iPhoneOS SDK as an arm64e
Mach-O bundle aligned to 16 KiB (-Wl,-segalign,0x4000), pairs it with
package/hal/Info.plist, signs with ldid (preserving CS_ADHOC on the main
executable), optionally appends audio/PeridotAudio.driver/... into an existing
NGPUADD2 gpuaddon.bin, and optionally merges its CDHash into owner-trust.bundle.

Examples:
    python3 scripts/build-peridot-audio-hal.py --check-sources
    python3 scripts/build-peridot-audio-hal.py --sdk /path/to/iPhoneOS27.2.sdk --output-dir out/audio-hal --dry-run
    python3 scripts/build-peridot-audio-hal.py --sdk /path/to/iPhoneOS27.2.sdk --output-dir out/audio-hal \\
        --addon out/gpu-addon/gpuaddon.bin --owner-trust out/gpu-addon/owner-trust.bundle
    python3 scripts/build-peridot-audio-hal.py --pack-only --bundle /path/to/PeridotAudio.driver \\
        --addon out/gpu-addon/gpuaddon.bin --owner-trust out/gpu-addon/owner-trust.bundle --output-dir out/audio-hal
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import plistlib
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent

BUNDLE_NAME = "PeridotAudio.driver"
EXECUTABLE = "PeridotAudio"
IDENTIFIER = "org.unixnu.peridot.audio"
USER_CLIENT = "PeridotAudioUserClient"
FACTORY_SYMBOL = "PeridotAudioFactory"
ADDON_PREFIX = f"audio/{BUNDLE_NAME}"


def load_pack_helper():
    path = HERE / "pack-native-metal-addon.py"
    spec = importlib.util.spec_from_file_location("pack_native_metal_addon", path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"failed to load helper: {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def find_hal_dir(device: Path) -> Path:
    for candidate in (device / "package/hal", device / "kits/peridot/hal", ROOT / "package/hal"):
        if (candidate / "PeridotAudioPlugIn.c").is_file() and (candidate / "Info.plist").is_file():
            return candidate
    raise FileNotFoundError(f"hal/PeridotAudioPlugIn.c and hal/Info.plist not found under {device}")


def validate_info_plist(info_path: Path) -> dict:
    info = plistlib.loads(info_path.read_bytes())
    if info.get("CFBundleExecutable") != EXECUTABLE:
        raise ValueError(f"unexpected CFBundleExecutable: {info.get('CFBundleExecutable')!r}")
    if info.get("CFBundleIdentifier") != IDENTIFIER:
        raise ValueError(f"unexpected CFBundleIdentifier: {info.get('CFBundleIdentifier')!r}")
    clients = info.get("AudioServerPlugIn_IOKitUserClients", [])
    if USER_CLIENT not in clients:
        raise ValueError(f"Info.plist missing {USER_CLIENT} in AudioServerPlugIn_IOKitUserClients")
    factories = info.get("CFPlugInFactories", {})
    if FACTORY_SYMBOL not in factories.values():
        raise ValueError(f"Info.plist missing {FACTORY_SYMBOL} in CFPlugInFactories")
    return info


def check_sources(device: Path) -> int:
    hal_dir = find_hal_dir(device)
    src_path = hal_dir / "PeridotAudioPlugIn.c"
    abi_path = hal_dir.parent / "PeridotAudioAbi.h"
    info_path = hal_dir / "Info.plist"

    if not abi_path.is_file():
        print(f"ERROR: missing {abi_path}")
        return 1
    info = validate_info_plist(info_path)
    src_text = src_path.read_text(encoding="utf-8", errors="replace")
    if FACTORY_SYMBOL not in src_text:
        print(f"ERROR: {src_path} does not define {FACTORY_SYMBOL}")
        return 1
    bad_vm_protect = [
        (idx + 1, line.strip())
        for idx, line in enumerate(src_text.splitlines())
        if "vm_protect(" in line and "0x1000" in line
    ]
    if bad_vm_protect:
        print(f"ERROR: hardcoded 4 KiB vm_protect in {src_path}: {bad_vm_protect}")
        return 1
    if "halPageSize()" not in src_text:
        print(f"ERROR: expected dynamic halPageSize() helper in {src_path}")
        return 1

    print(f"[hal] {BUNDLE_NAME}: OK")
    print(f"  - source: {src_path}")
    print(f"  - abi:    {abi_path}")
    print(f"  - plist:  {info_path} (id={info['CFBundleIdentifier']}, exec={info['CFBundleExecutable']})")
    print(f"  - page-size safety: dynamic halPageSize(), 0 hardcoded 4 KiB vm_protect calls")
    return 0


def build_compile_cmd(
    clang: str,
    sdk: Path,
    src_path: Path,
    out_exe: Path,
    target: str,
    min_ios: str,
) -> list[str]:
    return [
        clang,
        "-target",
        target,
        "-isysroot",
        str(sdk),
        f"-mios-version-min={min_ios}",
        "-bundle",
        "-Os",
        "-Wall",
        "-Wno-unused-function",
        "-fvisibility=hidden",
        "-Wl,-segalign,0x4000",
        "-framework",
        "CoreAudio",
        "-framework",
        "CoreFoundation",
        "-framework",
        "IOKit",
        "-o",
        str(out_exe),
        str(src_path),
    ]


def sign_hal_bundle(ldid: str, bundle: Path) -> str:
    executable = bundle / EXECUTABLE
    if not executable.is_file():
        raise ValueError(f"missing bundle executable: {executable}")
    # Sign the bundle for CodeResources, then re-sign the main executable directly
    # because ldid's recursive bundle path drops CS_ADHOC on the binary.
    for target in (bundle, executable):
        subprocess.run(
            [ldid, "-Cadhoc", "-Hsha256", "-M", "-S", f"-I{IDENTIFIER}", str(target)],
            check=True,
        )
    return read_cdhash(ldid, executable)


def read_cdhash(ldid: str, executable: Path) -> str:
    result = subprocess.run(
        [ldid, "-h", str(executable)],
        check=True,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    match = re.search(r"^CDHash=([a-f0-9]{40})$", result.stdout, re.M)
    if match is None or "flags=0x2(adhoc)" not in result.stdout:
        raise ValueError(f"{executable} lacks a valid adhoc CDHash signature:\n{result.stdout}")
    return match.group(1)


def merge_owner_trust(pack, existing_bundle: bytes, new_hashes: list[str]) -> tuple[bytes, int]:
    modules = pack.trust_modules(existing_bundle)
    if not modules:
        raise ValueError("empty owner-trust.bundle")
    if len(modules) < 2:
        raise ValueError("expected official trust modules plus optional owner module")
    # Preserve every official module byte-for-byte; merge into the trailing owner module
    # (detected cleanly by checking whether the caller already appended an owner module).
    official = modules[:-1]
    owner_hashes = pack.validate_trust_module(modules[-1])
    merged = sorted({h.hex() for h in owner_hashes} | set(new_hashes))
    updated = pack.build_owner_trust(official, merged, expected_count=len(official))
    return updated, len(modules)


def pack_hal_into_addon(pack, addon_bytes: bytes, bundle: Path) -> tuple[bytes, list[tuple[str, int, bytes]], int]:
    files = [entry for entry in pack.read_addon(addon_bytes) if not entry[0].startswith("audio/")]
    existing_names = {entry[0] for entry in files}
    added = 0
    for path in sorted(bundle.rglob("*")):
        if path.is_symlink():
            raise ValueError(f"symlinks are not supported in NGPUADD2 addon: {path}")
        if not path.is_file():
            continue
        rel = path.relative_to(bundle).as_posix()
        name = f"{ADDON_PREFIX}/{rel}"
        if len(name.encode("utf-8")) + 1 > 160:
            raise ValueError(f"addon entry path exceeds 160 bytes: {name}")
        if name in existing_names:
            raise ValueError(f"duplicate addon entry: {name}")
        mode = 0o755 if path == bundle / EXECUTABLE else 0o644
        existing_names.add(name)
        files.append((name, mode, path.read_bytes()))
        added += 1
    if not added:
        raise ValueError(f"empty HAL bundle directory: {bundle}")
    packed = pack.pack_addon(files)
    if pack.read_addon(packed) != files:
        raise ValueError("NGPUADD2 readback mismatch after adding PeridotAudio.driver")
    return packed, files, added


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--device", type=Path, default=ROOT, help="Device repo containing package/hal/")
    parser.add_argument("--output-dir", type=Path, help="Output directory for PeridotAudio.driver and artifacts")
    parser.add_argument("--bundle", type=Path, help="Prebuilt PeridotAudio.driver (used with --pack-only)")
    parser.add_argument("--pack-only", action="store_true", help="Skip compilation and only sign/pack an existing bundle")
    parser.add_argument("--clang", default="clang", help="Clang binary for arm64e iOS cross-compilation")
    parser.add_argument("--sdk", type=Path, help="Path to iPhoneOS27.2.sdk")
    parser.add_argument("--target", default="arm64e-apple-ios27.0", help="LLVM target triple")
    parser.add_argument("--min-ios", default="27.0", help="Minimum iOS deployment target")
    parser.add_argument("--ldid", default="ldid", help="Path to ldid signing tool")
    parser.add_argument("--no-sign", action="store_true", help="Assume --bundle is already adhoc-signed")
    parser.add_argument("--addon", type=Path, help="Base NGPUADD2 gpuaddon.bin to extend with audio/PeridotAudio.driver")
    parser.add_argument("--owner-trust", type=Path, help="Existing owner-trust.bundle to append PeridotAudio CDHash into")
    parser.add_argument("--dry-run", action="store_true", help="Print commands without compiling or writing artifacts")
    parser.add_argument("--check-sources", action="store_true", help="Validate HAL source, ABI header, plist, and 16K safety")
    args = parser.parse_args()

    device = args.device.resolve()
    if args.check_sources:
        return check_sources(device)

    if not args.output_dir:
        parser.error("--output-dir is required unless --check-sources is given")
    output = args.output_dir.resolve()

    if args.pack_only:
        if not args.bundle:
            parser.error("--pack-only requires --bundle")
        bundle = args.bundle.resolve()
        validate_info_plist(bundle / "Info.plist")
    else:
        if not args.sdk:
            parser.error("--sdk is required when compiling (or pass --pack-only / --check-sources)")
        hal_dir = find_hal_dir(device)
        validate_info_plist(hal_dir / "Info.plist")
        bundle = output / BUNDLE_NAME
        cmd = build_compile_cmd(
            clang=args.clang,
            sdk=args.sdk.resolve(),
            src_path=hal_dir / "PeridotAudioPlugIn.c",
            out_exe=bundle / EXECUTABLE,
            target=args.target,
            min_ios=args.min_ios,
        )
        if args.dry_run:
            print("[dry-run] " + " ".join(cmd))
            print(f"[dry-run] copy {hal_dir / 'Info.plist'} -> {bundle / 'Info.plist'}")
            if not args.no_sign:
                print(f"[dry-run] {args.ldid} -Cadhoc -Hsha256 -M -S -I{IDENTIFIER} {bundle}")
                print(f"[dry-run] {args.ldid} -Cadhoc -Hsha256 -M -S -I{IDENTIFIER} {bundle / EXECUTABLE}")
            return 0
        output.mkdir(parents=True, exist_ok=True)
        bundle.mkdir(parents=True, exist_ok=True)
        subprocess.run(cmd, check=True)
        shutil.copy2(hal_dir / "Info.plist", bundle / "Info.plist")

    if args.dry_run:
        print(f"[dry-run] pack {bundle} -> {output / 'gpuaddon.bin'} (prefix={ADDON_PREFIX})")
        return 0

    output.mkdir(parents=True, exist_ok=True)
    hal_cdhash = read_cdhash(args.ldid, bundle / EXECUTABLE) if args.no_sign else sign_hal_bundle(args.ldid, bundle)
    report: dict = {
        "bundle": str(bundle),
        "identifier": IDENTIFIER,
        "executable": EXECUTABLE,
        "hal_cdhash": hal_cdhash,
        "target": args.target,
        "min_ios": args.min_ios,
        "segalign": "0x4000",
    }

    if args.addon or args.owner_trust:
        pack = load_pack_helper()
        if args.addon:
            base_bytes = args.addon.read_bytes()
            packed, files, added = pack_hal_into_addon(pack, base_bytes, bundle)
            addon_out = output / "gpuaddon.bin"
            addon_out.write_bytes(packed)
            report.update(
                {
                    "base_addon_sha256": sha256(base_bytes),
                    "addon_out": str(addon_out),
                    "addon_sha256": sha256(packed),
                    "addon_bytes": len(packed),
                    "addon_entries": len(files),
                    "audio_entries": added,
                }
            )
        if args.owner_trust:
            trust_in = args.owner_trust.read_bytes()
            updated_trust, mod_count = merge_owner_trust(pack, trust_in, [hal_cdhash])
            trust_out = output / "owner-trust.bundle"
            trust_out.write_bytes(updated_trust)
            report.update(
                {
                    "base_owner_trust_sha256": sha256(trust_in),
                    "owner_trust_out": str(trust_out),
                    "owner_trust_sha256": sha256(updated_trust),
                    "owner_trust_modules": mod_count,
                }
            )

    (output / "audio-hal-report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
