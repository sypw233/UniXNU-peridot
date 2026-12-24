#!/usr/bin/env python3
"""Put the peridot device package into a Mu-Silicium checkout.

The checkout supplies the SoC, ACPI and vendor driver packages.  This
repository supplies the peridot platform description, the UniXNU boot manager
and the vendor DXE binaries that the phone's firmware does not ship in the
Mu-Silicium tree.  Run it once per checkout, before the firmware build:

    scripts/apply-peridot-firmware.py --uefi ../Mu-Silicium

The build driver calls it as the board preflight, with the checkout in
UNIXNU_UEFI.
"""
from pathlib import Path
import argparse
import hashlib
import os
import shutil
import sys
import tarfile

HERE = Path(__file__).resolve().parent
FILES = HERE / 'firmware'

ENTRY_ARG_HOB_GUID = '0xDAEE82E6, 0x8090, 0x4E72, { 0xBF, 0xB9, 0x78, 0xC1, 0x3C, 0xD4, 0xE3, 0x59 }'

# The bootloader reads the phone's own firmware device tree from the boot image.
# The small hardware.dtb compiled from dts/peridot.dts is only the input the XNU
# ADT is generated from; packing it into the boot image never reaches the kernel.
BOOT_DTB_SOURCE = 'Resources/DTBs/peridot.dtb'
BOOT_DTB_TARGET = 'build/peridot/firmware.dtb'
BOOT_DTB_BYTES = 710660
BOOT_DTB_SHA256 = '5dd198f8dfeb25883723aba93a22ee6a3b6194b4efec2cff2d04b1bb602c8e09'


def copy_tree(source, destination):
    changed = []
    for path in sorted(source.rglob('*')):
        if path.is_dir():
            continue
        target = destination / path.relative_to(source)
        if target.is_file() and target.read_bytes() == path.read_bytes():
            continue
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, target)
        changed.append(target)
    return changed


def patch_text(path, replacements):
    raw = path.read_bytes()
    crlf = b'\r\n' in raw
    text = raw.decode().replace('\r\n', '\n')
    for old, new in replacements:
        if new in text:
            continue
        if old not in text:
            raise SystemExit(f'{path}: expected patch site is missing')
        text = text.replace(old, new, 1)
    if crlf:
        text = text.replace('\n', '\r\n')
    path.write_bytes(text.encode())
    print(f'peridot firmware: patched {path}')


def patch_sec(uefi):
    sec = uefi / 'Silicon/Silicium/SiliciumPkg/Sec'
    patch_text(sec / 'AArch64/ModuleEntryPoint.S', [
        ("ASM_FUNC (_ModuleEntryPoint)\n  // Do Platform Specific Initialization",
         "ASM_FUNC (_ModuleEntryPoint)\n  mov   x19, x0\n\n  // Do Platform Specific Initialization"),
        ("  // Set Jump Location\n  ldr   x0, =ASM_PFX (SecEntry)",
         "  // Set Jump Location\n  mov   x0, x19\n  ldr   x16, =ASM_PFX (SecEntry)"),
        ("  // Jump to C Code\n  blr   x0", "  // Jump to C Code\n  blr   x16"),
    ])
    patch_text(sec / 'Sec.c', [
        ('#include "Sec.h"\n', '#include "Sec.h"\n\nSTATIC CONST EFI_GUID mEntryArgHobGuid = { ' + ENTRY_ARG_HOB_GUID + ' };\n\nSTATIC UINT64 mBootArg;\n'),
        ("  PrePeiSetHobList (HobList);\n",
         "  PrePeiSetHobList (HobList);\n\n  if (mBootArg != 0) {\n    VOID *Hob = BuildGuidHob (&mEntryArgHobGuid, sizeof (mBootArg));\n    if (Hob != NULL) {\n      CopyMem (Hob, &mBootArg, sizeof (mBootArg));\n    }\n  }\n"),
        ("VOID\nSecEntry (VOID)\n{\n  // Disable Data Cache",
         "VOID\nSecEntry (IN UINT64 BootArg)\n{\n  mBootArg = BootArg;\n\n  // Disable Data Cache"),
    ])


def extract_binaries(archive, destination):
    if not archive.is_file():
        return None
    marker = destination / 'peridot'
    if marker.is_dir():
        return None
    destination.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive, 'r:gz') as tar:
        try:
            tar.extractall(destination, filter='data')
        except TypeError:
            tar.extractall(destination)
    return marker


def stage_boot_dtb(uefi, tree):
    """Copy the firmware device tree into the build tree for the bootimg step."""
    source = uefi / BOOT_DTB_SOURCE
    if not source.is_file():
        raise SystemExit(f'{source}: peridot firmware DTB is missing')
    data = source.read_bytes()
    if data[:4] != b'\xd0\x0d\xfe\xed':
        raise SystemExit(f'{source}: not a flattened device tree')
    if len(data) != BOOT_DTB_BYTES or hashlib.sha256(data).hexdigest() != BOOT_DTB_SHA256:
        raise SystemExit(f'{source}: firmware DTB does not match the pinned peridot tree')
    target = tree / BOOT_DTB_TARGET
    if target.is_file() and target.read_bytes() == data:
        return target, False
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(data)
    return target, True


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--uefi', type=Path, default=os.environ.get('UNIXNU_UEFI'),
                        help='Mu-Silicium checkout (default: UNIXNU_UEFI)')
    args = parser.parse_args()
    if not args.uefi:
        parser.error('the Mu-Silicium checkout is not known: pass --uefi DIR or set UNIXNU_UEFI')
    uefi = args.uefi.expanduser().resolve()
    if not (uefi / 'Resources/Scripts/mkbootimg.py').is_file():
        parser.error(f'{uefi} is not a Mu-Silicium checkout')
    changed = copy_tree(FILES / 'Platforms', uefi / 'Platforms')
    changed += copy_tree(FILES / 'Resources', uefi)
    patch_sec(uefi)
    binaries = extract_binaries(FILES / 'Binaries/peridot.tar.gz', uefi / 'Binaries')
    for path in changed:
        print(f'peridot firmware: {path.relative_to(uefi)}')
    if binaries:
        print(f'peridot firmware: {binaries.relative_to(uefi)} (vendor DXE binaries)')
    tree = Path.cwd()
    if 'UNIXNU_DEVICE' in os.environ and (tree / 'build').is_dir():
        target, staged = stage_boot_dtb(uefi, tree)
        if staged:
            print(f'peridot firmware: {target.relative_to(tree)} (boot image device tree from {BOOT_DTB_SOURCE})')
    if not changed and not binaries:
        print(f'peridot firmware: {uefi} is already current')
    return 0


if __name__ == '__main__':
    sys.exit(main())
