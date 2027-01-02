#!/usr/bin/env python3
"""Build Peridot SM8635 peripheral driver archives (Batch 3 / Batch 4 / Batch 5 / Batch 6).

Supports incremental builds with clang -MMD header dependency caching and
per-batch archive packaging so mainline can enable Batch 3, Batch 4, Batch 5,
and Batch 6 independently in board.toml [kernel].archives and CONFIG_XNU_EXTRA_LD_ARCHIVES.

Examples:
    python3 scripts/build-peridot-peripherals.py --batch3
    python3 scripts/build-peridot-peripherals.py --batch4
    python3 scripts/build-peridot-peripherals.py --batch5
    python3 scripts/build-peridot-peripherals.py --batch6
    python3 scripts/build-peridot-peripherals.py --all
    python3 scripts/build-peridot-peripherals.py --all --check-sources
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]

CXX_ONLY_FLAGS = (
    '-fno-rtti',
    '-fno-exceptions',
    '-fno-threadsafe-statics',
    '-fno-c++-static-destructors',
    '-nostdinc++',
)


@dataclass(frozen=True)
class Unit:
    name: str
    rel_path: str
    c_mode: bool = False
    late_init: bool = False
    record_kind: str = 'cpp'  # 'cpp' or 'c'


BATCH_UNITS: dict[str, tuple[str, tuple[Unit, ...]]] = {
    'batch3': (
        'libPeridotPeripheralsB3.a',
        (
            Unit('PeridotThermal', 'PeridotThermal.cpp', c_mode=False, late_init=True, record_kind='cpp'),
            Unit('PeridotThermalProbe', 'PeridotThermalProbe.cpp', c_mode=False, late_init=False, record_kind='cpp'),
            Unit('PeridotBoardClock', 'PeridotBoardClock.cpp', c_mode=False, late_init=False, record_kind='cpp'),
            Unit('PeridotBacklight', 'PeridotBacklight.cpp', c_mode=False, late_init=True, record_kind='cpp'),
            Unit('PeridotBacklightProbe', 'PeridotBacklightProbe.cpp', c_mode=False, late_init=False, record_kind='cpp'),
            Unit('PeridotPowerGov', 'PeridotPowerGov.cpp', c_mode=False, late_init=False, record_kind='cpp'),
            Unit('PeridotUsbSerial', 'PeridotUsbSerial.cpp', c_mode=False, late_init=False, record_kind='cpp'),
            Unit('QcomCamCci', 'QcomCamCci.c', c_mode=True, late_init=False, record_kind='c'),
            Unit('PeridotCameraProbe', 'PeridotCameraProbe.cpp', c_mode=False, late_init=False, record_kind='cpp'),
        ),
    ),
    'batch4': (
        'libPeridotPeripheralsB4.a',
        (
            Unit('FatVolume', 'qcom/FatVolume.c', c_mode=True, late_init=False, record_kind='c'),
            Unit('QcomGlink', 'qcom/QcomGlink.c', c_mode=True, late_init=False, record_kind='c'),
            Unit('QcomMdt', 'qcom/QcomMdt.c', c_mode=True, late_init=False, record_kind='c'),
            Unit('QcomQmp', 'qcom/QcomQmp.c', c_mode=True, late_init=False, record_kind='c'),
            Unit('QcomQrtr', 'qcom/QcomQrtr.c', c_mode=True, late_init=False, record_kind='c'),
            Unit('QcomRpmh', 'qcom/QcomRpmh.c', c_mode=True, late_init=False, record_kind='c'),
            Unit('QcomSmem', 'qcom/QcomSmem.c', c_mode=True, late_init=False, record_kind='c'),
            Unit('QcomSmp2p', 'qcom/QcomSmp2p.c', c_mode=True, late_init=False, record_kind='c'),
            Unit('PeridotQcomBus', 'PeridotQcomBus.cpp', c_mode=False, late_init=False, record_kind='cpp'),
            Unit('PeridotAdspProbe', 'PeridotAdspProbe.cpp', c_mode=False, late_init=False, record_kind='cpp'),
            Unit('PeridotBattmgr', 'PeridotBattmgr.cpp', c_mode=False, late_init=False, record_kind='cpp'),
            Unit('PeridotBattery', 'PeridotBattery.cpp', c_mode=False, late_init=True, record_kind='cpp'),
            Unit('PeridotBatteryProbe', 'PeridotBatteryProbe.cpp', c_mode=False, late_init=False, record_kind='cpp'),
        ),
    ),
    'batch5': (
        'libPeridotPeripheralsB5.a',
        (
            Unit('PeridotAudioReach', 'PeridotAudioReach.cpp', c_mode=False, late_init=False, record_kind='cpp'),
            Unit('PeridotAudio', 'PeridotAudio.cpp', c_mode=False, late_init=True, record_kind='cpp'),
            Unit('PeridotAudioProbe', 'PeridotAudioProbe.cpp', c_mode=False, late_init=False, record_kind='cpp'),
        ),
    ),
    'batch6': (
        'libPeridotPeripheralsB6.a',
        (
            Unit('PeridotWpssProbe', 'PeridotWpssProbe.cpp', c_mode=False, late_init=False, record_kind='cpp'),
            Unit('PeridotWifiStubs', 'PeridotWifiStubs.cpp', c_mode=False, late_init=False, record_kind='cpp'),
            Unit('WifiNet', 'WifiNet.cpp', c_mode=False, late_init=True, record_kind='cpp'),
            Unit('PeridotFastrpc', 'PeridotFastrpc.cpp', c_mode=False, late_init=False, record_kind='cpp'),
            Unit('PeridotSensor', 'PeridotSensor.cpp', c_mode=False, late_init=False, record_kind='cpp'),
            Unit('PeridotSensorHid', 'PeridotSensorHid.cpp', c_mode=False, late_init=True, record_kind='cpp'),
            Unit('PeridotBt', 'PeridotBt.cpp', c_mode=False, late_init=True, record_kind='cpp'),
            Unit('PeridotBtProbe', 'PeridotBtProbe.cpp', c_mode=False, late_init=False, record_kind='cpp'),
        ),
    ),
}


def find_source(rel_path: str, search_dirs: list[Path]) -> Path:
    for base in search_dirs:
        candidate = base / rel_path
        if candidate.is_file():
            return candidate
    raise FileNotFoundError(f'{rel_path} not found under {[str(d) for d in search_dirs]}')


def load_check_object(tree: Path):
    for scripts_dir in (tree / 'scripts', ROOT / 'scripts'):
        helper = scripts_dir / 'kernel_target.py'
        if helper.is_file():
            spec = importlib.util.spec_from_file_location('peridot_kernel_target', helper)
            if spec and spec.loader:
                module = importlib.util.module_from_spec(spec)
                spec.loader.exec_module(module)
                return getattr(module, 'check_object', None)
    return None


def find_ar_tool() -> list[str]:
    if sys.platform == 'darwin' and shutil.which('xcrun'):
        return ['xcrun', 'ar']
    for name in ('llvm-ar', 'ar'):
        if shutil.which(name):
            return [name]
    return ['ar']


def find_objcopy_tool() -> str:
    for name in ('llvm-objcopy', 'objcopy'):
        path = shutil.which(name)
        if path:
            return path
    return 'llvm-objcopy'


def build_compile_command(
    record: dict,
    source: Path,
    obj_path: Path,
    depfile: Path,
    include_dirs: list[Path],
    c_mode: bool,
) -> tuple[Path, list[str]]:
    args = record['arguments']
    cmd: list[str] = []
    record_name = Path(record['file']).name
    idx = 0
    while idx < len(args):
        token = args[idx]
        if token == record['file'] or (
            token.endswith(('.c', '.cpp', '.cc', '.mm')) and token.replace('\\', '/').split('/')[-1] == record_name
        ):
            cmd.append(str(source))
        elif token == '-o':
            cmd.extend(['-o', str(obj_path)])
            idx += 1
        elif token in ('-MF', '-MT', '-MQ', '-MJ'):
            idx += 1
        elif token in ('-MD', '-MMD', '-MP'):
            pass
        elif token.startswith('-fsanitize'):
            pass
        elif token.startswith('-std='):
            cmd.append('-std=gnu11' if c_mode else token)
        elif c_mode and (token in CXX_ONLY_FLAGS or token.startswith('-stdlib=')):
            pass
        else:
            cmd.append(token)
        idx += 1

    for inc in include_dirs:
        cmd.extend(['-I', str(inc)])
    cmd.extend(['-MMD', '-MF', str(depfile)])
    cmd.extend(['-Os', '-Wno-missing-designated-field-initializers', '-Wno-unused-command-line-argument'])
    if cmd and cmd[0] == '/opt/unixnu-linux/llvm/bin/clang-24':
        cmd[0] = os.environ.get('WIFINET_CLANG', cmd[0])
    return Path(record['directory']), cmd


def parse_depfile(depfile: Path, cwd: Path) -> list[str]:
    raw = depfile.read_text(encoding='utf-8', errors='replace')
    unwrapped = raw.replace('\\\r\n', ' ').replace('\\\n', ' ')
    colon = -1
    i = 0
    while i < len(unwrapped):
        ch = unwrapped[i]
        if ch == '\\' and i + 1 < len(unwrapped):
            i += 2
            continue
        if ch == ':':
            colon = i
            break
        i += 1
    if colon < 0:
        raise ValueError(f'malformed depfile: {depfile}')
    rhs = unwrapped[colon + 1 :]
    paths: list[str] = []
    token: list[str] = []
    i = 0
    while i < len(rhs):
        ch = rhs[i]
        if ch == '\\' and i + 1 < len(rhs):
            token.append(rhs[i + 1])
            i += 2
            continue
        if ch == '$' and i + 1 < len(rhs) and rhs[i + 1] == '$':
            token.append('$')
            i += 2
            continue
        if ch.isspace():
            if token:
                paths.append(''.join(token))
                token = []
            i += 1
            continue
        token.append(ch)
        i += 1
    if token:
        paths.append(''.join(token))
    resolved = set()
    for entry in paths:
        p = Path(entry)
        if not p.is_absolute():
            p = cwd / p
        resolved.add(str(p.resolve()))
    return sorted(resolved)


def deps_fingerprint(dep_paths: list[str]) -> str | None:
    hasher = hashlib.sha256()
    for path_str in dep_paths:
        p = Path(path_str)
        if not p.is_file():
            return None
        hasher.update(path_str.encode('utf-8'))
        hasher.update(b'\0')
        hasher.update(hashlib.sha256(p.read_bytes()).digest())
        hasher.update(b'\n')
    return hasher.hexdigest()


def stamp_matches(stamp_path: Path, depfile: Path, identity: str, target_obj: Path) -> bool:
    if not (target_obj.is_file() and stamp_path.is_file() and depfile.is_file()):
        return False
    try:
        payload = json.loads(stamp_path.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        return False
    if payload.get('identity') != identity:
        return False
    deps = payload.get('deps')
    digest = payload.get('deps_sha256')
    if not isinstance(deps, list) or not digest:
        return False
    return deps_fingerprint(deps) == digest


def generate_hid_abi_header(device: Path, tree: Path, out_dir: Path) -> Path | None:
    """Emit OriginalHidDeviceABI.h for PeridotSensorHid when the V57AP ABI JSON is present."""
    for base in (device / 'scripts', tree / 'scripts', ROOT / 'scripts'):
        abi_path = base / 'hid-device-24A446-v57ap.json'
        if not abi_path.is_file():
            continue
        abi = json.loads(abi_path.read_text(encoding='utf-8'))
        size_val = abi['instance_size']
        size_str = size_val if isinstance(size_val, str) else hex(size_val)
        lines = [
            '// SPDX-License-Identifier: BSD-2-Clause-Patent',
            f'// Generated from {abi_path.name} for arm64e iOS 27 (24A446) IOHIDDevice.',
            '#pragma once',
            '#include <IOKit/IOService.h>',
            '#include <IOKit/IOMemoryDescriptor.h>',
            '#include <IOKit/IOReportTypes.h>',
            'typedef enum {',
            '    kIOHIDReportTypeInput = 0,',
            '    kIOHIDReportTypeOutput,',
            '    kIOHIDReportTypeFeature,',
            '    kIOHIDReportTypeCount',
            '} IOHIDReportType;',
            'class IOHIDDevice : public IOService {',
            ' OSDeclareAbstractStructors(IOHIDDevice)',
            f' unsigned char originalPrivate[{size_str}-sizeof(IOService)];',
            'public:',
            ' using IOService::setProperty;',
            ' IOReturn Dispatch(IORPC) override;',
            ' void free() override;',
            ' bool init(OSDictionary *properties=nullptr) override;',
            ' bool setProperty(const OSSymbol *,OSObject *) override;',
            ' bool willTerminate(IOService *,IOOptionBits) override;',
            ' IOReturn configureReport(IOReportChannelList *,IOReportConfigureAction,void *,void *) override;',
            ' IOReturn updateReport(IOReportChannelList *,IOReportUpdateAction,void *,void *) override;',
            ' bool start(IOService *) override;',
            ' void stop(IOService *) override;',
            ' bool handleOpen(IOService *,IOOptionBits,void *) override;',
            ' void handleClose(IOService *,IOOptionBits) override;',
            ' bool handleIsOpen(const IOService *) const override;',
            ' bool matchPropertyTable(OSDictionary *,SInt32 *) override;',
            ' IOReturn message(UInt32,IOService *,void *) override;',
            ' IOReturn newUserClient(task_t,void *,UInt32,OSDictionary *,IOUserClient **) override;',
        ]
        for i in range(168, len(abi['slots'])):
            if i == 171:
                lines.append(' virtual OSString *newTransportString() const;')
            elif i == 173:
                lines.append(' virtual OSString *newProductString() const;')
            elif i == 180:
                lines.append(' virtual IOReturn newReportDescriptor(IOMemoryDescriptor **) const=0;')
            elif i == 181:
                lines.append(' virtual IOReturn handleReport(IOMemoryDescriptor *,IOHIDReportType,IOOptionBits);')
            else:
                lines.append(f' virtual __attribute__((deprecated("Unclassified ABI"))) void opaque{i}();')
        lines.append('};')
        lines.append(f'static_assert(sizeof(IOHIDDevice)=={size_str},"Actual original IOHIDDevice instance extent");')
        out_dir.mkdir(parents=True, exist_ok=True)
        hdr = out_dir / 'OriginalHidDeviceABI.h'
        hdr.write_text('\n'.join(lines) + '\n', encoding='utf-8')
        return hdr
    return None


def check_sources(selected_batches: list[str], search_dirs: list[Path], extra_include_dirs: list[Path] | None = None) -> int:
    include_re = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.M)
    inc_dirs = list(search_dirs) + list(extra_include_dirs or [])
    missing = 0
    for batch in selected_batches:
        archive_name, units = BATCH_UNITS[batch]
        print(f'[{batch}] {archive_name}: {len(units)} units')
        for unit in units:
            src = find_source(unit.rel_path, search_dirs)
            text = src.read_text(encoding='utf-8', errors='replace')
            local_includes = sorted(set(include_re.findall(text)))
            unresolved = []
            for inc in local_includes:
                candidates = [src.parent / inc] + [d / inc for d in inc_dirs]
                if not any(c.is_file() for c in candidates):
                    unresolved.append(inc)
            if unit.late_init:
                sym = f'__GLOBAL__sub_I_{src.name}'
                if sym not in text and not any(
                    u.name.endswith('Probe') and sym in find_source(u.rel_path, search_dirs).read_text(encoding='utf-8', errors='replace')
                    for u in units
                ):
                    print(f'  WARNING: late-init symbol {sym} not referenced by probes in {batch}')
            status = 'OK' if not unresolved else f'MISSING_HEADERS={unresolved}'
            print(f'  - {unit.name} ({unit.rel_path}, {"C" if unit.c_mode else "C++"}'
                  f'{", late-init" if unit.late_init else ""}): {status}')
            if unresolved:
                missing += len(unresolved)
    return 1 if missing else 0


def build_batch(
    batch: str,
    selected_modules: set[str] | None,
    search_dirs: list[Path],
    include_dirs: list[Path],
    out_dir: Path,
    cpp_record: dict,
    c_record: dict,
    check_object,
    dry_run: bool,
) -> Path:
    archive_name, units = BATCH_UNITS[batch]
    batch_out = out_dir / batch
    batch_out.mkdir(parents=True, exist_ok=True)
    ar_tool = find_ar_tool()
    objcopy_tool = find_objcopy_tool()

    final_objs: list[Path] = []
    cached = 0
    built = 0
    for unit in units:
        if selected_modules and unit.name not in selected_modules:
            continue
        source = find_source(unit.rel_path, search_dirs)
        obj = batch_out / f'{unit.name}.o'
        late_obj = batch_out / f'{unit.name}.late.o' if unit.late_init else obj
        depfile = batch_out / f'{unit.name}.d'
        stamp = batch_out / f'{unit.name}.stamp.json'
        record = c_record if unit.record_kind == 'c' else cpp_record
        cwd, cmd = build_compile_command(record, source, obj, depfile, include_dirs, unit.c_mode)
        identity = hashlib.sha256(
            source.read_bytes()
            + b'\0'
            + json.dumps(cmd).encode('utf-8')
            + b'\0'
            + (b'late' if unit.late_init else b'direct')
        ).hexdigest()

        if stamp_matches(stamp, depfile, identity, late_obj):
            cached += 1
            final_objs.append(late_obj)
            continue

        built += 1
        if dry_run:
            print(f'[dry-run] ({cwd}) ' + ' '.join(cmd))
            if unit.late_init:
                print(
                    f'[dry-run] {objcopy_tool} --remove-section=__DATA,__mod_init_func '
                    f'--globalize-symbol=__GLOBAL__sub_I_{source.name} {obj} {late_obj}'
                )
            final_objs.append(late_obj)
            continue

        subprocess.run(cmd, cwd=cwd, check=True)
        if check_object is not None:
            check_object(obj.read_bytes(), source.name)

        if unit.late_init:
            subprocess.run(
                [
                    objcopy_tool,
                    '--remove-section=__DATA,__mod_init_func',
                    f'--globalize-symbol=__GLOBAL__sub_I_{source.name}',
                    str(obj),
                    str(late_obj),
                ],
                check=True,
            )

        deps = parse_depfile(depfile, cwd)
        digest = deps_fingerprint(deps)
        if digest is None:
            raise RuntimeError(f'Missing dependency while hashing {depfile}')
        stamp.write_text(
            json.dumps({'identity': identity, 'deps': deps, 'deps_sha256': digest}, indent=2) + '\n',
            encoding='utf-8',
        )
        final_objs.append(late_obj)

    archive = out_dir / archive_name
    manifest_key = hashlib.sha256(
        '\n'.join(f'{p.name}:{p.stat().st_size if p.is_file() else 0}' for p in final_objs).encode('utf-8')
    ).hexdigest()
    manifest_path = batch_out / 'archive.sha256'
    if not dry_run:
        if built == 0 and archive.is_file() and manifest_path.is_file() and manifest_path.read_text().strip() == manifest_key:
            print(f'Reusing unchanged {archive} ({cached}/{len(final_objs)} objects cached)')
            return archive
        archive.unlink(missing_ok=True)
        subprocess.run([*ar_tool, 'rcs', str(archive), *(str(p) for p in final_objs)], check=True)
        manifest_path.write_text(manifest_key + '\n', encoding='utf-8')
        print(f'{archive} (built={built}, cached={cached})')
    else:
        print(f'[dry-run] {" ".join(ar_tool)} rcs {archive} ' + ' '.join(str(p) for p in final_objs))
    return archive


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--batch3', action='store_true', help='Build Batch 3 (Thermal/BoardClock/Backlight/PowerGov)')
    parser.add_argument('--batch4', action='store_true', help='Build Batch 4 (qcom/QcomBus/ADSP/Battery)')
    parser.add_argument('--batch5', action='store_true', help='Build Batch 5 (AudioReach/AW88261/PeridotAudio)')
    parser.add_argument('--batch6', action='store_true', help='Build Batch 6 (Wi-Fi WPSS/FastRPC/QSH Sensors/SensorHid)')
    parser.add_argument('--all', action='store_true', help='Build Batch 3, Batch 4, Batch 5, and Batch 6 archives')
    parser.add_argument('--module', action='append', default=[], help='Restrict build to named unit(s)')
    parser.add_argument('--tree', type=Path, default=ROOT, help='Assembled build tree containing build/xnu/ios-obj')
    parser.add_argument('--device', type=Path, help='Device repository checkout containing package/')
    parser.add_argument('--out-dir', type=Path, help='Output directory for objects and archives')
    parser.add_argument('--dry-run', action='store_true', help='Print commands without executing compiler/ar')
    parser.add_argument('--check-sources', action='store_true', help='Verify all source files and local header includes')
    parser.add_argument('--print-archives', action='store_true', help='Print archive names that would be emitted')
    args = parser.parse_args()

    selected: list[str] = []
    if args.all:
        selected = ['batch3', 'batch4', 'batch5', 'batch6']
    else:
        if args.batch3:
            selected.append('batch3')
        if args.batch4:
            selected.append('batch4')
        if args.batch5:
            selected.append('batch5')
        if args.batch6:
            selected.append('batch6')
    if not selected:
        selected = ['batch3', 'batch4', 'batch5', 'batch6']

    if args.print_archives:
        for b in selected:
            print(BATCH_UNITS[b][0])
        return 0

    tree = args.tree.resolve()
    device = (args.device or tree).resolve()
    search_dirs: list[Path] = []
    for candidate in (device / 'package', device / 'kits/peridot', tree / 'package', tree / 'kits/peridot'):
        if candidate.is_dir() and candidate not in search_dirs:
            search_dirs.append(candidate)

    extra_inc: list[Path] = []
    for base in (tree, device):
        for ath_inc in (base / 'drivers/Ath12kWifi/include', base / 'Ath12kWifi/include'):
            if ath_inc.is_dir() and ath_inc not in extra_inc:
                extra_inc.append(ath_inc)
    tmp_abi_dir: Path | None = None
    if 'batch6' in selected:
        gen_root = (args.out_dir or (tree / 'build/peridot-peripherals')).resolve() / 'batch6'
        if args.check_sources and not args.out_dir:
            import tempfile
            tmp_abi_dir = Path(tempfile.mkdtemp(prefix='peridot-b6-abi-'))
            gen_root = tmp_abi_dir
        hdr = generate_hid_abi_header(device, tree, gen_root)
        if hdr is not None:
            extra_inc.insert(0, hdr.parent)

    if args.check_sources:
        try:
            return check_sources(selected, search_dirs, extra_inc)
        finally:
            if tmp_abi_dir is not None:
                shutil.rmtree(tmp_abi_dir, ignore_errors=True)

    obj_root = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    cpp_rec_path = obj_root / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    c_rec_path = obj_root / 'osfmk/DEVELOPMENT/startup.o.json'
    if not cpp_rec_path.is_file() or not c_rec_path.is_file():
        raise SystemExit(
            f'Missing XNU compile records under {obj_root}; build the kernel once first '
            f'(or pass --check-sources / --print-archives).'
        )

    cpp_record = json.loads(cpp_rec_path.read_text(encoding='utf-8').strip().rstrip(','))
    c_record = json.loads(c_rec_path.read_text(encoding='utf-8').strip().rstrip(','))
    include_dirs = list(search_dirs) + list(extra_inc)
    osfmk_inc = tree / '.cache/xnu-work/osfmk'
    if osfmk_inc.is_dir():
        include_dirs.append(osfmk_inc)

    out_dir = (args.out_dir or (tree / 'build/peridot-peripherals')).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    check_object = load_check_object(tree)
    selected_modules = set(args.module) if args.module else None

    for batch in selected:
        build_batch(
            batch=batch,
            selected_modules=selected_modules,
            search_dirs=search_dirs,
            include_dirs=include_dirs,
            out_dir=out_dir,
            cpp_record=cpp_record,
            c_record=c_record,
            check_object=check_object,
            dry_run=args.dry_run,
        )
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
