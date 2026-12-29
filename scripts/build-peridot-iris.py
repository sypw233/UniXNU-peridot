#!/usr/bin/env python3
"""Build Peridot SM8635 Batch 7 Iris VPU30/33 H.264 decoder archive (libPeridotIris.a).

Standalone entry point modeled on scripts/build-peridot-peripherals.py so mainline can
merge and enable Batch 7 independently without conflicting with Batch 3/4/5/6/8 edits
to build-peridot-peripherals.py.

Runtime link dependency:
    Requires Batch 4 archive libPeridotPeripheralsB4.a (PeridotQcomBus, QcomMdt, QcomRpmh)
    plus XNU kernel symbols (g_kernel_kmod_info, armcpu_spi_attach weak_import, IOKit, VFS).

Examples:
    python3 scripts/build-peridot-iris.py
    python3 scripts/build-peridot-iris.py --check-sources
    python3 scripts/build-peridot-iris.py --print-archives
    python3 scripts/build-peridot-iris.py --dry-run --tree /path/to/assembled-tree
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]

ARCHIVE_NAME = 'libPeridotIris.a'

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


IRIS_UNITS: tuple[Unit, ...] = (
    Unit('PeridotIris', 'PeridotIris.cpp', c_mode=False, late_init=False, record_kind='cpp'),
    Unit('PeridotIrisService', 'PeridotIrisService.cpp', c_mode=False, late_init=True, record_kind='cpp'),
)

# Symbols expected from Batch 4 (libPeridotPeripheralsB4.a) and XNU kernel.
BATCH4_REQUIRED_SYMBOLS: tuple[str, ...] = (
    'qcom_mdt_parse',
    'qcom_mdt_span',
    'qcom_mdt_metadata_size',
    'qcom_mdt_metadata',
    'qcom_mdt_place',
    'qcom_cmd_db_find',
    'qcom_rpmh_level_index',
    'peridot_qcom_bus_ensure',
    'peridot_qcom_apps_smmu_lock',
    'peridot_qcom_apps_smmu_unlock',
    'peridot_qcom_rpmh_send',
    'peridot_qcom_wait_wpss_done',
)

# Headers expected in search_dirs (package/ or kits/peridot/).
LOCAL_HEADERS: tuple[str, ...] = (
    'PeridotIris.h',
    'PeridotIrisAbi.h',
    'PeridotIrisTestStream.h',
    'PeridotQcomBus.h',
    'qcom/QcomMdt.h',
    'qcom/QcomRpmh.h',
    'qcom/QcomScm.h',
)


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


def check_sources(search_dirs: list[Path]) -> int:
    include_re = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.M)
    errors = 0
    unit_texts: dict[str, str] = {}
    print(f'[batch7] {ARCHIVE_NAME}: {len(IRIS_UNITS)} units')

    for unit in IRIS_UNITS:
        src = find_source(unit.rel_path, search_dirs)
        text = src.read_text(encoding='utf-8', errors='replace')
        unit_texts[unit.rel_path] = text
        local_includes = sorted(set(include_re.findall(text)))
        unresolved = []
        for inc in local_includes:
            candidates = [src.parent / inc] + [d / inc for d in search_dirs]
            if not any(c.is_file() for c in candidates):
                unresolved.append(inc)
        status = 'OK' if not unresolved else f'MISSING_HEADERS={unresolved}'
        print(f'  - {unit.name} ({unit.rel_path}, {"C" if unit.c_mode else "C++"}'
              f'{", late-init" if unit.late_init else ""}): {status}')
        if unresolved:
            errors += len(unresolved)

    # Check transitive local header includes too
    for hdr in LOCAL_HEADERS:
        hdr_path = None
        for d in search_dirs:
            cand = d / hdr
            if cand.is_file():
                hdr_path = cand
                break
        if hdr_path is None:
            print(f'  MISSING_LOCAL_HEADER: {hdr}')
            errors += 1
            continue
        htext = hdr_path.read_text(encoding='utf-8', errors='replace')
        for inc in sorted(set(include_re.findall(htext))):
            candidates = [hdr_path.parent / inc] + [d / inc for d in search_dirs]
            if not any(c.is_file() for c in candidates):
                print(f'  MISSING_TRANSITIVE_HEADER: {hdr} -> {inc}')
                errors += 1

    # Verify late-init symbol references across the batch
    for unit in IRIS_UNITS:
        if not unit.late_init:
            continue
        sym = f'__GLOBAL__sub_I_{Path(unit.rel_path).name}'
        if not any(sym in txt for txt in unit_texts.values()):
            print(f'  MISSING_LATE_INIT_REF: {sym}')
            errors += 1

    # Verify Batch 4 provider files declare the required symbols
    b4_sources = ('PeridotQcomBus.h', 'qcom/QcomMdt.h', 'qcom/QcomRpmh.h', 'qcom/QcomScm.h',
                  'PeridotQcomBus.cpp', 'qcom/QcomMdt.c', 'qcom/QcomRpmh.c')
    b4_corpus = ''
    for rel in b4_sources:
        for d in search_dirs:
            cand = d / rel
            if cand.is_file():
                b4_corpus += '\n' + cand.read_text(encoding='utf-8', errors='replace')
                break
    for sym in BATCH4_REQUIRED_SYMBOLS:
        if not re.search(rf'\b{re.escape(sym)}\b', b4_corpus):
            print(f'  MISSING_BATCH4_SYMBOL: {sym}')
            errors += 1

    # Verify internal bridge symbols between PeridotIris.cpp and PeridotIrisService.cpp
    bridge_syms = (
        'peridot_iris_service_start',
        'peridot_iris_uc_get_info',
        'peridot_iris_uc_open_session',
        'peridot_iris_uc_register_output',
        'peridot_iris_uc_submit_and_poll',
        'peridot_iris_uc_requeue_output',
        'peridot_iris_uc_drain_flush',
        'peridot_iris_uc_close_session',
        'peridot_iris_uc_close_owner',
        'peridot_iris_uc_user_log',
    )
    def_re = re.compile(r'extern\s+"C"\s+[\w\s\*]+?\b(\w+)\s*\([^;]*\)\s*\{')
    defs = set()
    for txt in unit_texts.values():
        defs.update(def_re.findall(txt))
    for sym in bridge_syms:
        if sym not in defs:
            print(f'  MISSING_BRIDGE_DEF: {sym}')
            errors += 1

    if errors == 0:
        print(f'[batch7] check-sources OK (0 missing headers, {len(BATCH4_REQUIRED_SYMBOLS)} Batch 4 deps, '
              f'{len(bridge_syms)} internal bridge defs verified)')
    return 1 if errors else 0


def build_iris(
    search_dirs: list[Path],
    include_dirs: list[Path],
    out_dir: Path,
    cpp_record: dict,
    check_object,
    dry_run: bool,
) -> Path:
    batch_out = out_dir / 'batch7'
    batch_out.mkdir(parents=True, exist_ok=True)
    ar_tool = find_ar_tool()
    objcopy_tool = find_objcopy_tool()

    final_objs: list[Path] = []
    cached = 0
    built = 0
    for unit in IRIS_UNITS:
        source = find_source(unit.rel_path, search_dirs)
        obj = batch_out / f'{unit.name}.o'
        late_obj = batch_out / f'{unit.name}.late.o' if unit.late_init else obj
        depfile = batch_out / f'{unit.name}.d'
        stamp = batch_out / f'{unit.name}.stamp.json'
        cwd, cmd = build_compile_command(cpp_record, source, obj, depfile, include_dirs, unit.c_mode)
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

    archive = out_dir / ARCHIVE_NAME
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
    parser.add_argument('--tree', type=Path, default=ROOT, help='Assembled build tree containing build/xnu/ios-obj')
    parser.add_argument('--device', type=Path, help='Device repository checkout containing package/')
    parser.add_argument('--out-dir', type=Path, help='Output directory for objects and archive')
    parser.add_argument('--dry-run', action='store_true', help='Print commands without executing compiler/ar')
    parser.add_argument('--check-sources', action='store_true', help='Verify source files, local headers, and cross-unit symbols')
    parser.add_argument('--print-archives', action='store_true', help='Print archive name that would be emitted')
    args = parser.parse_args()

    if args.print_archives:
        print(ARCHIVE_NAME)
        return 0

    tree = args.tree.resolve()
    device = (args.device or tree).resolve()
    search_dirs: list[Path] = []
    for candidate in (device / 'package', device / 'kits/peridot', tree / 'package', tree / 'kits/peridot'):
        if candidate.is_dir() and candidate not in search_dirs:
            search_dirs.append(candidate)

    if args.check_sources:
        return check_sources(search_dirs)

    obj_root = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    cpp_rec_path = obj_root / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    if not cpp_rec_path.is_file():
        raise SystemExit(
            f'Missing XNU compile record {cpp_rec_path}; build the kernel once first '
            f'(or pass --check-sources / --print-archives).'
        )

    cpp_record = json.loads(cpp_rec_path.read_text(encoding='utf-8').strip().rstrip(','))
    include_dirs = list(search_dirs)
    osfmk_inc = tree / '.cache/xnu-work/osfmk'
    if osfmk_inc.is_dir():
        include_dirs.append(osfmk_inc)

    out_dir = (args.out_dir or (tree / 'build/peridot-iris')).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    check_object = load_check_object(tree)

    build_iris(
        search_dirs=search_dirs,
        include_dirs=include_dirs,
        out_dir=out_dir,
        cpp_record=cpp_record,
        check_object=check_object,
        dry_run=args.dry_run,
    )
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
