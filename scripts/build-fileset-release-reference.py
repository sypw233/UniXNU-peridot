#!/usr/bin/env python3
"""Build a symbol-bearing RELEASE comparison kernel in an isolated output tree."""
import json
import os
import re
import shutil
import hashlib
import argparse
import fnmatch
import importlib.util
from pathlib import Path
import subprocess
import sys
import time

try:
    import fcntl
except ImportError:
    fcntl = None

repo = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--tree', required=True, type=Path, help='prepared XNU build tree of the OS profile')
parser.add_argument('--lto', action='store_true', help='enable the RELEASE default link-time optimization')
parser.add_argument('--clean', action='store_true', help='discard the private reference source and objects before building')
options = parser.parse_args()
mode = 'lto' if options.lto else 'snapshot'
root = options.tree.resolve()
output = root / 'build/xnu/fileset-reference'
if options.lto and os.environ.get('PERIDOT_ISOLATE_LTO') == '1':
    output = output.with_name('fileset-reference-lto')
final = output / 'mach.release.bcm2837.unstripped.noctf'
sdk = root / '.cache/fakeroot'
source = output / 'source'
work = root / '.cache/xnu-work'

lock_handle = None
if fcntl is not None:
    lock_path = root / 'build/xnu/.fileset-reference.lock'
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    lock_handle = lock_path.open('a+')
    fcntl.flock(lock_handle, fcntl.LOCK_EX)

def _adreno_reference_archive(base):
    for candidate in ('build/adreno735/libAdreno735.a', 'build/adreno740/libAdreno740.a'):
        if (base / candidate).is_file():
            return candidate
    return 'build/adreno735/libAdreno735.a'


REFERENCE_ARCHIVE_PATHS = (
    _adreno_reference_archive(root),
    'build/native-legacy-display/libNativeLegacyDisplay.late.a',
    'build/peridot-touch/libPeridotTouch.a',
    'build/peridot-peripherals/libPeridotPeripheralsB3.a',
    'build/peridot-peripherals/libPeridotPeripheralsB5.a',
    'build/peridot-iris/libPeridotIris.a',
    'build/peridot-peripherals/libPeridotPeripheralsB4.a',
    'build/peridot-peripherals/libPeridotPeripheralsB6.a',
    'build/peridot-wpss/libPeridotAth11k.a',
    'build/peridot-kernel-stubs/libPeridotKernelStubs.a',
)

CORE_ARCHIVE_PATHS = (
    'build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a',
    'build/libpthread-kernel/libpthread_kernel.a',
    'build/armdt-platform/libArmDTPlatform.a',
    'build/armcpu/libArmCpu.a',
    'build/sheng-source-storage/libShengSourceStorage.a',
    'build/sheng-platform-power/libShengPlatformPower.a',
)

REQUIRED_STRONG_BOARD_SYMBOLS = {
    '_NativeAdrenoGmuContextBringup',
    '_boot_progress_cancel_scanout',
    '_boot_progress_ext',
    '_boot_progress_ext_wide',
    '_boot_progress_prepare_scanout',
    '_boot_progress_pulse_anchor',
    '_boot_progress_stage',
    '_native_legacy_clients_dump',
    '_native_legacy_direct_snapshot',
    '_native_legacy_display_late_probe',
    '_native_legacy_display_probe',
    '_native_legacy_prepare_report',
    '_native_legacy_properties_now',
    '_native_legacy_state_words',
    '_native_legacy_swap_timeline',
    '_native_touch_probe',
    '_sheng_gpu_power_probe',
    '_nw_wifi_start',
    '_nw_wifi_step',
    '_nw_wifi_stop',
    '_nw_wifi_control_transport_set',
    '_nw_ahb_start',
    '_nw_wifi_set_platform',
}

REQUIRED_BOARD_SYMBOLS = REQUIRED_STRONG_BOARD_SYMBOLS | {
    '_boot_progress_banner_rows',
    '_boot_progress_banner_text',
    '_boot_progress_page_text',
    '_boot_progress_panic_text',
    '_boot_progress_poll',
    '_boot_progress_profile_rows',
    '_boot_progress_spawn_rows',
    '_boot_progress_tag',
}


def file_hash(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def tree_hash(path):
    """Hash inputs by content; follow SDK header-directory links as the compiler does."""
    if not path.is_dir():
        raise SystemExit(f'missing build tree input: {path}')
    digest = hashlib.sha256()
    for directory, dirs, files in os.walk(path, followlinks=True):
        dirs[:] = sorted(name for name in dirs if name != '.git')
        for name in sorted(files):
            item = Path(directory) / name
            digest.update(str(item.relative_to(path)).encode() + b'\0')
            digest.update(bytes.fromhex(file_hash(item)))
    return digest.hexdigest()


def binary_flag(name, default='0'):
    value = os.environ.get(name, default)
    if value not in ('0', '1'):
        raise SystemExit(f'{name} must be 0 or 1')
    return value


def linked_objects(directory, lto):
    if lto:
        objects = (directory / 'nonltolink.filelist').read_text().splitlines()
        generated = directory / 'justlto.o'
        objects += [str(p) for p in sorted(generated.glob('*.o'))] if generated.is_dir() else [str(generated)]
    else:
        objects = (directory / 'link.filelist').read_text().splitlines()
        objects += [str(directory / name) for name in
                    ('version.o', 'lastkerneldataconst.o', 'lastkernelconstructor.o')
                    if (directory / name).is_file()]
    return [str(Path(name) if Path(name).is_absolute() else directory / name)
            for name in objects if name.strip()]


def require_link_phase(directory, lto, returncode, build_log, log_path):
    """Only repair comparison-link exports after compilation reached the link."""
    errors = re.findall(
        r'^(?:.*?:\d+(?::\d+)?: (?:fatal )?error:.*|'
        r'(?:clang(?:\+\+)?|fatal error): (?:fatal )?error:.*)$', build_log, re.M)
    filelist = directory / ('nonltolink.filelist' if lto else 'link.filelist')
    compile_errors = [error for error in errors
                      if 'linker command failed' not in error]
    if compile_errors or not filelist.is_file():
        detail = '\n'.join(compile_errors[:5]) or f'Link input list was not generated: {filelist}'
        raise SystemExit(f'RELEASE reference compilation failed ({returncode}); log {log_path}\n{detail}')


def reusable(final, stamp, identity):
    try:
        saved = stamp.read_text().splitlines()
        return len(saved) >= 2 and saved[0] == identity and saved[1] == file_hash(final)
    except OSError:
        return False


def install_reference(built, identity):
    if not built.is_file():
        raise SystemExit(f'RELEASE reference build did not produce {built}')
    temporary = final.with_suffix('.tmp')
    shutil.copyfile(built, temporary)
    # ld64 localizes symbols that are intentionally absent from the export list,
    # but the probe patcher reads every defined nlist entry (llvm-nm -n).
    listed = subprocess.run([xcrun, 'nm', '-Um', str(temporary)], capture_output=True,
                            text=True, env=env, check=True)
    final_names = set()
    strong_names = set()
    for line in listed.stdout.splitlines():
        match = re.search(r'\s(_[^\s]+)$', line)
        if not match:
            continue
        symbol = match.group(1)
        final_names.add(symbol)
        if 'undefined' not in line and ' weak ' not in f' {line} ':
            strong_names.add(symbol)
    missing_final = sorted(REQUIRED_BOARD_SYMBOLS - final_names)
    if missing_final:
        temporary.unlink(missing_ok=True)
        raise SystemExit('final reference binary lacks required board symbols: ' + ', '.join(missing_final))
    weak_final = sorted(REQUIRED_STRONG_BOARD_SYMBOLS - strong_names)
    if weak_final:
        temporary.unlink(missing_ok=True)
        raise SystemExit('final reference binary lacks strong board symbols: ' + ', '.join(weak_final))
    os.replace(temporary, final)
    stamp_temporary = stamp.with_suffix('.tmp')
    stamp_temporary.write_text(identity + '\n' + file_hash(final) + '\n')
    os.replace(stamp_temporary, stamp)
    print('reference', final)


def compiler_version():
    toolchain = Path(os.environ.get('UNIXNU_TOOLCHAIN', ''))
    candidates = [
        Path(os.environ.get('CROSS_CLANG', '')),
        toolchain / 'llvm/bin/clang',
        toolchain / 'CommandLineTools/usr/bin/clang',
    ]
    for candidate in candidates:
        if not str(candidate) or not candidate.is_file():
            continue
        try:
            version = subprocess.check_output([str(candidate), '--version'], text=True)
            return '\n'.join(line for line in version.splitlines()
                             if not line.startswith('InstalledDir:')) + '\n'
        except (OSError, subprocess.CalledProcessError) as error:
            raise SystemExit(f'cannot read compiler version from {candidate}: {error}')
    raise SystemExit('cannot locate the CROSS_CLANG compiler for cache identity')


def validate_archive_report(archive, report, check_sources=False, object_path=None, generated_path=None):
    try:
        record = json.loads(report.read_text())
    except (OSError, ValueError) as error:
        raise SystemExit(f'missing or invalid archive report {report}: {error}')
    if record.get('archive_sha256') != file_hash(archive):
        raise SystemExit(f'archive digest does not match {report}: {archive}')
    if check_sources:
        sources = record.get('source_sha256')
        if not isinstance(sources, dict) or not sources:
            raise SystemExit(f'{report} has no source_sha256 map')
        for name, digest in sources.items():
            path = root / name
            if not path.is_file() or file_hash(path) != digest:
                raise SystemExit(f'rebuild {archive.name} after changing {name}')
    for key, path in (
        ('compiled_object_sha256', object_path),
        ('generated_abi_sha256', generated_path),
    ):
        if path is None:
            continue
        if not path.is_file() or record.get(key) != file_hash(path):
            raise SystemExit(f'rebuild {archive.name}: {key} does not match {path}')


def archive_inputs():
    archives = [root / 'build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a']
    forced = [root / f'build/{folder}/{name}' for folder, name in (
        ('libpthread-kernel', 'libpthread_kernel.a'),
        ('armdt-platform', 'libArmDTPlatform.a'),
        ('armcpu', 'libArmCpu.a'),
    )]
    source_storage = root / 'build/sheng-source-storage/libShengSourceStorage.a'
    if not source_storage.is_file():
        raise SystemExit(f'missing required source-storage archive: {source_storage}')
    # ld64 ignores a later -force_load for an archive path already added as a
    # plain archive, so keep SourceStorage out of the plain list and force-load
    # BootLog.o/BootProcessWorker.o together with the storage implementation.
    forced.append(source_storage)
    platform_power = root / 'build/sheng-platform-power/libShengPlatformPower.a'
    if not platform_power.is_file():
        raise SystemExit(f'missing required PMGR archive: {platform_power}')
    forced.append(platform_power)
    for relative in REFERENCE_ARCHIVE_PATHS:
        path = root / relative
        if not path.is_file():
            raise SystemExit(f'missing required peridot archive: {path}')
        forced.append(path)
    missing = [path for path in archives + forced if not path.is_file()]
    if missing:
        raise SystemExit('missing required kernel archive: ' + ', '.join(map(str, missing)))
    display_archive = root / 'build/native-legacy-display/libNativeLegacyDisplay.late.a'
    validate_archive_report(
        display_archive,
        display_archive.with_name('build-report.json'),
        check_sources=True,
        object_path=root / 'build/native-legacy-display/NativeLegacyDisplay.o',
        generated_path=root / 'build/native-legacy-display/OriginalLegacyFramebufferABI.h',
    )
    validate_archive_report(source_storage, source_storage.with_name('report.json'))
    ubsan_object = root / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/san/DEVELOPMENT/ubsan_minimal.o'
    if not ubsan_object.is_file():
        raise SystemExit(f'missing required UBSAN runtime object: {ubsan_object}')
    forced.append(ubsan_object)
    return archives, forced


def configured_owner_header():
    owner_data_header = root / 'build/xnu/owner-data-volume.h'
    lines = owner_data_header.read_text().splitlines(keepends=True) if owner_data_header.is_file() else []
    for macro, value in (
        ('XNU_OWNER_DATA_VOLUME_UUID', os.environ.get('XNU_OWNER_DATA_VOLUME_UUID')),
        ('XNU_OWNER_CACHE_VOLUME_UUID', os.environ.get('XNU_OWNER_CACHE_VOLUME_UUID')),
        ('XNU_OWNER_ROOT_VOLUME_UUID', os.environ.get('XNU_OWNER_ROOT_VOLUME_UUID')),
    ):
        if not value:
            continue
        expected = f'#define {macro} "{value.upper()}"\n'
        for index, line in enumerate(lines):
            if line.startswith(f'#define {macro} '):
                lines[index] = expected
                break
        else:
            lines.insert(0, expected)
    return ''.join(lines)


def source_identity(owner_header_bytes, compiler, host_include):
    digest = hashlib.sha256()
    digest.update(hashlib.sha256(Path(__file__).read_bytes()).digest())
    digest.update(tree_hash(sdk).encode())
    digest.update(compiler.encode())
    digest.update(host_include.encode())
    digest.update(owner_header_bytes)
    digest.update(subprocess.check_output(
        ['git', '-C', str(work), 'rev-parse', 'HEAD']))
    digest.update(subprocess.check_output(
        ['git', '-C', str(work), 'diff', '--binary', 'HEAD']))
    untracked = subprocess.check_output(
        ['git', '-C', str(work), 'ls-files', '--others', '--exclude-standard'],
        text=True,
    ).splitlines()
    for name in sorted(untracked):
        path = work / name
        digest.update(name.encode() + b'\0')
        digest.update(hashlib.sha256(path.read_bytes()).digest())
    for name in (
        'UNIXNU_TOOLCHAIN',
        'UNIXNU_IOS_VERSION',
        'UNIXNU_XNU_ARCH',
        'UNIXNU_HOST_OS_VERSION',
        'UNIXNU_XNU_DARWIN',
        'UNIXNU_XNU_VERSION',
        'UNIXNU_XNU_TARGET',
        'UNIXNU_XCRUN',
        'UNIXNU_HOST_INCLUDE',
        'BISON_PKGDATADIR',
        'UNIXNU_CSH',
    ):
        digest.update(f'{name}={os.environ.get(name, "")}'.encode() + b'\0')
    for name in sorted(key for key in os.environ
                       if key.startswith(('UNIXNU_', 'XNU_', 'RC_', 'CCC_'))
                       or key in ('CC', 'CXX', 'LD')):
        digest.update(f'{name}={os.environ[name]}'.encode() + b'\0')
    for relative in CORE_ARCHIVE_PATHS + REFERENCE_ARCHIVE_PATHS:
        path = root / relative
        digest.update(relative.encode() + b'\0')
        if path.is_file():
            digest.update(bytes.fromhex(file_hash(path)))
        else:
            digest.update(b'missing\0')
    for path in archives + forced:
        digest.update(str(path).encode() + b'\0')
        digest.update(bytes.fromhex(file_hash(path)))
    return digest.hexdigest()


def incremental_state(compiler, arch, ios_version):
    return {
        'schema': 1,
        'mode': mode,
        'root': str(root),
        'platform': sys.platform,
        'compiler': compiler,
        'toolchain': Path(os.environ['UNIXNU_TOOLCHAIN']).name,
        'arch': arch,
        'ios_version': ios_version,
    }


def sync_private_source():
    if not source.exists():
        shutil.copytree(work, source, symlinks=True,
                        ignore=shutil.ignore_patterns('.git'))
        return
    for directory, dirs, files in os.walk(source):
        dirs[:] = [name for name in dirs if name != '.git']
        relative = Path(directory).relative_to(source)
        counterpart = work / relative
        for name in files:
            private = Path(directory) / name
            upstream = counterpart / name
            if not upstream.exists() and not private.is_symlink():
                private.unlink()
    shutil.copytree(work, source, symlinks=True, dirs_exist_ok=True,
                    ignore=shutil.ignore_patterns('.git'))


def touch_changed_sources(previous_manifest, previous_mtimes):
    manifest = {str(p.relative_to(source)): hashlib.sha256(p.read_bytes()).hexdigest()
                for p in source.rglob('*') if p.is_file()}
    if previous_manifest:
        stamp = time.time_ns()
        for name, digest in manifest.items():
            path = source / name
            if not path.is_file() or path.is_symlink():
                continue
            if previous_manifest.get(name) != digest:
                os.utime(path, ns=(stamp, stamp))
            elif name in previous_mtimes:
                os.utime(path, ns=(previous_mtimes[name], previous_mtimes[name]))
    (output / 'source-sha256.json').write_text(json.dumps(manifest, indent=2) + '\n')


archives, forced = archive_inputs()
native_pan = binary_flag('XNU_NATIVE_PAN', '1')
source_crypto = binary_flag('XNU_SOURCE_CORECRYPTO14', '1')
if source_crypto != '1':
    raise SystemExit('the namespaced RELEASE reference requires XNU_SOURCE_CORECRYPTO14=1')
boot_progress = binary_flag('XNU_BOOT_PROGRESS', '0')
if boot_progress != '0':
    raise SystemExit('XNU_BOOT_PROGRESS=1 requires scripts/build-boot-progress.py and libBootProgress.a; '
                     'the peridot device repository has no such builder')
init_signal_log = binary_flag('XNU_PERIDOT_INIT_SIGNAL_LOG', '0')
sheng_pmgr = binary_flag('XNU_SHENG_PMGR', '1')
native_legacy_display = binary_flag('XNU_NATIVE_LEGACY_DISPLAY', '0')
peridot_touch = binary_flag('XNU_PERIDOT_TOUCH', '0')
peridot_peripherals = binary_flag('XNU_PERIDOT_PERIPHERALS', '0')
peridot_iris = binary_flag('XNU_PERIDOT_IRIS', '0')
native_arch_timer = binary_flag('XNU_NATIVE_ARCH_TIMER', '1')
native_mobile_display = binary_flag('XNU_NATIVE_MOBILE_DISPLAY', '0')
native_cs_hash_cache = binary_flag('XNU_NATIVE_CS_HASH_CACHE', '0')
native_trust_cache = binary_flag('XNU_NATIVE_TRUST_CACHE', '0')
source_mockfs = binary_flag('XNU_SOURCE_MOCKFS', '0')
dt_panic_region = binary_flag('XNU_DT_PANIC_REGION', '0')
zone_pgz_probe = binary_flag('XNU_ZONE_PGZ_ALIGNMENT_PROBE', '0')
owner_root_audit = binary_flag('XNU_OWNER_ROOT_AUDIT', '0')
owner_root_trust = binary_flag('XNU_OWNER_ROOT_TRUST', '0')
verified_root_probe = binary_flag('XNU_VERIFIED_ROOT_PROBE', '0')
adreno_firmware_probe = binary_flag('XNU_ADRENO_FIRMWARE_PROBE', '0')
adreno_pm4_probe = binary_flag('XNU_ADRENO_PM4_PROBE', '0')
smmu4k_probe = binary_flag('XNU_SMMU4K_PROBE', '0')
constant_uploads_probe = binary_flag('XNU_CONSTANT_UPLOADS_PROBE', '0')
native_offline_gpu = binary_flag('XNU_NATIVE_OFFLINE_GPU', '0')
# Owner offline-cache / boot-manifest / Data / union-SystemOS hooks are
# DEVELOPMENT-only instruments. This comparison kernel is RELEASE and must
# not inherit them from peridot_defconfig / the surrounding unixnu env, or
# kern_exec.c fails #error / undeclared dyld_flags under !DEVELOPMENT.
owner_cache_mount = '0'
owner_cache_startup = '0'
owner_boot_manifest = '0'
owner_data_mount = '0'
native_ram_block = '0'
owner_union_systemos = '0'
native_air_init = '0'
owner_cryptex_files = '0'
owner_cache_carrier = '0'
owner_cache_carrier_wrong = '0'
owner_data_header = root / 'build/xnu/owner-data-volume.h'
owner_header_text = configured_owner_header()
if owner_header_text:
    owner_data_header.parent.mkdir(parents=True, exist_ok=True)
    # Rewriting identical content bumps the mtime and makes every later
    # kern_exec.o compile (-include) rerun; keep the timestamp when unchanged.
    if not owner_data_header.is_file() or owner_data_header.read_text() != owner_header_text:
        owner_data_header.write_text(owner_header_text)
if owner_boot_manifest == '1' and 'XNU_OWNER_ROOT_VOLUME_UUID' not in owner_header_text:
    raise SystemExit('owner boot manifest requires XNU_OWNER_ROOT_VOLUME_UUID in '
                     f'{owner_data_header}; set the observed OS root volume UUID')
host_memory = os.sysconf('SC_PHYS_PAGES') * os.sysconf('SC_PAGE_SIZE')
host_cpus = os.cpu_count() or 1
host_include = os.environ.get('UNIXNU_HOST_INCLUDE', '')
if not host_include and sys.platform == 'linux':
    candidate = Path('/usr/include/x86_64-linux-gnu')
    if (candidate / 'bsd/unistd.h').is_file():
        host_include = str(candidate)
toolchain = Path(os.environ['UNIXNU_TOOLCHAIN']) / 'CommandLineTools'
toolchain_bin = toolchain / 'usr/bin'
xcode_bin = toolchain.parent / 'XcodeDefault.xctoolchain/usr/bin'
ios_version = os.environ.get('UNIXNU_IOS_VERSION', '26.0')
arch = os.environ.get('UNIXNU_XNU_ARCH', 'arm64')
cross_flags = '-mllvm -disable-atexit-based-global-dtor-lowering'
if arch == 'arm64e':
    cross_flags += ' -fptrauth-function-pointer-type-discrimination'
env = dict(os.environ, KERNEL_SDKROOT=str(sdk),
           PATH=f'{toolchain_bin}:{xcode_bin}:{os.environ.get("PATH", "")}',
           HOST_OS_VERSION=os.environ.get('UNIXNU_HOST_OS_VERSION', '15.0'),
           HOST_CC=str(toolchain / 'usr/bin/xnu-host-cc'),
           HOST_GM4=str(repo / 'scripts/linux/gm4'),
           HOST_SDKROOT=str(toolchain / 'SDKs/MacOSX.sdk'),
           MIGCOM=str(toolchain / 'usr/libexec/migcom'),
           PLATFORM='iPhoneOS',
           XNU_TOOLCHAIN_BIN=f'{toolchain_bin} {toolchain / "usr/libexec"} {xcode_bin}',
           UNIXNU_SDKROOT=str(sdk),
           UNIXNU_SDK_VERSION='17.0',
           UNIXNU_PLATFORM_PATH=str(sdk / 'Platforms/iPhoneOS.platform'),
           CROSS_CLANG=str(toolchain.parent / 'llvm/bin/clang'),
           DARWIN_TRIPLE=f'{arch}-apple-ios{ios_version}',
           CROSS_EXTRA_FLAGS=cross_flags,
           XNU_AVAILABILITY_PL=str(sdk/'usr/local/libexec/availability.pl'))
xcrun = os.environ.get('UNIXNU_XCRUN', str(repo / 'scripts/linux/xcrun'))
if host_include:
    env['CPATH'] = host_include + (os.pathsep + env['CPATH'] if env.get('CPATH') else '')
firehose = sdk / 'usr/local/lib/kernel/libfirehose_kernel.a'
if sys.platform == 'linux' and not firehose.is_file():
    subprocess.run(['bash', repo / 'scripts/build-firehose.sh'], cwd=repo, env=env, check=True)

compiler = compiler_version()
identity = source_identity(owner_header_text.encode(), compiler, host_include)
stamp = output / 'source-state.sha256'
if reusable(final, stamp, identity):
    print(f'reference present for current sources: {final}')
    raise SystemExit(0)
if output.exists():
    build_root = (root / 'build/xnu').resolve()
    output_resolved = output.resolve()
    if build_root not in output_resolved.parents:
        raise SystemExit(f'refusing to replace reference output outside {build_root}: {output_resolved}')
    state_path = output / 'incremental-state.json'
    try:
        saved_state = json.loads(state_path.read_text())
    except (OSError, ValueError):
        saved_state = None
    current_state = incremental_state(compiler, arch, ios_version)
    if options.clean or saved_state != current_state:
        print(f'replacing incompatible reference build for source state {identity[:16]}')
        shutil.rmtree(output_resolved)
    else:
        print(f'incrementally rebuilding reference for source state {identity[:16]}')
output.mkdir(parents=True, exist_ok=True)
previous_manifest = {}
manifest_path = output / 'source-sha256.json'
try:
    previous_manifest = json.loads(manifest_path.read_text())
except (OSError, ValueError):
    pass
previous_mtimes = {
    str(path.relative_to(source)): path.stat().st_mtime_ns
    for path in source.rglob('*')
    if path.is_file() and not path.is_symlink()
} if source.exists() else {}
sync_private_source()
# The shared tree currently has this observation hook at file scope. The
# reference build disables observation hooks; repair only its private copy.
sleh = source / 'osfmk/arm64/sleh.c'
text = sleh.read_text()
misplaced = '\n\tboot_progress_user_breakpoint(state, esr);\n#if __has_feature(ptrauth_calls)'
if misplaced in text:
    sleh.write_text(text.replace(misplaced, '\n#if __has_feature(ptrauth_calls)', 1))
if sys.platform == 'linux':
    helper_path = repo / 'scripts/linux/prepare-xnu.py'
    spec = importlib.util.spec_from_file_location('prepare_xnu_reference', helper_path)
    helper = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(helper)
    helper.ROOT = output
    helper.XNU = source
    helper.FAKEROOT = sdk
    target_conditionals = sdk / 'usr/include/TargetConditionals.h'
    previous_target_conditionals = None
    if target_conditionals.is_file():
        stat = target_conditionals.stat()
        previous_target_conditionals = (target_conditionals.read_bytes(),
                                        stat.st_atime_ns, stat.st_mtime_ns)
    helper.rewrite_sources()
    if previous_target_conditionals and target_conditionals.read_bytes() == previous_target_conditionals[0]:
        os.utime(target_conditionals, ns=previous_target_conditionals[1:])
    csh = os.environ.get('UNIXNU_CSH')
    if csh:
        doconf = source / 'SETUP/config/doconf'
        doconf_text = doconf.read_text()
        lines = doconf_text.splitlines(keepends=True)
        if lines and lines[0].startswith('#!') and lines[0].strip() != f'#!{csh}':
            lines[0] = f'#!{csh}' + chr(10)
            doconf.write_text(''.join(lines))
    if host_include:
        config_makefile = source / 'SETUP/config/Makefile'
        config_text = config_makefile.read_text()
        include_flag = f'-I{host_include}'
        if include_flag not in config_text:
            config_text = config_text.replace(
                'CFLAGS = -isysroot $(HOST_SDKROOT)',
                f'CFLAGS = {include_flag} -isysroot $(HOST_SDKROOT)',
                1,
            )
            config_makefile.write_text(config_text)
    makeinc = source / 'makedefs/MakeInc.def'
    makeinc_text = makeinc.read_text()
    retention_marker = '# peridot required board symbol retention'
    retained_symbols = ' '.join(
        f'-Wl,-u,{symbol}' for symbol in sorted(REQUIRED_BOARD_SYMBOLS))
    retention_block = (f'\n\n{retention_marker}\n'
                       f'LDFLAGS_KERNEL += {retained_symbols}\n')
    base_makeinc = makeinc_text.split(retention_marker, 1)[0].rstrip()
    updated_makeinc = base_makeinc + retention_block
    if updated_makeinc != makeinc_text:
        makeinc.write_text(updated_makeinc)
host_queries = {
    'hw.physicalcpu': str(host_cpus),
    'hw.logicalcpu': str(host_cpus),
    'hw.memsize': str(host_memory),
}
for makefile in (source / 'Makefile', source / 'makedefs/MakeInc.top'):
    contents = makefile.read_text()
    updated = contents
    for query, value in host_queries.items():
        updated = updated.replace(f'/usr/sbin/sysctl -n {query}', f'printf {value}')
    if updated != contents:
        makefile.write_text(updated)
touch_changed_sources(previous_manifest, previous_mtimes)
(output / 'incremental-state.json').write_text(
    json.dumps(incremental_state(compiler, arch, ios_version), indent=2) + '\n')
flags = ('-Wno-reserved-identifier -Wno-pre-c11-compat '
         '-Wno-missing-designated-field-initializers -Wno-suggest-override '
         '-Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override '
         f'-Wno-ms-bitfield-padding -DXNU_NATIVE_PAN={native_pan} '
         f'-DXNU_SOURCE_CORECRYPTO14={source_crypto} -DXNU_BOOT_PROGRESS={boot_progress} '
         f'-DXNU_PERIDOT_INIT_SIGNAL_LOG={init_signal_log}')
if os.environ.get('XNU_ARM64_16K_PAGES') == '1':
    flags += ' -DXNU_ARM64_16K_PAGES=1'
vm_unix_types = ''
makefile_template = work / 'bsd/conf/Makefile.template'
if makefile_template.is_file() and 'FORCE_UNSAFE_TYPES' in makefile_template.read_text():
    vm_unix_types = '-DVM_UNSAFE_TYPES '
args = ['make','-C',str(source),'build','SDKROOT=iphoneos',
    'ARCH_CONFIGS=ARM64','MACHINE_CONFIGS=BCM2837','KERNEL_CONFIGS=RELEASE',
    'PLATFORM=iPhoneOS','PLATFORM_FOR_CONFIG=iPhoneOS',
    'TIGHTBEAMC=tightbeamc-not-supported','BUILD_DSYM=0',
    f'SYSCTL_HW_PHYSICALCPU={host_cpus}',f'SYSCTL_HW_LOGICALCPU={host_cpus}',
    f'LD_KERNEL_LIBS={sdk}/usr/local/lib/kernel/libcc_kext.a',
    'ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64e','LARGE_MEMORY_DEFINE=-UARM_LARGE_MEMORY',
    'ARM64_LINK_ADDR=0xfffffff007004000','ARM64_PLKSEG_ADDR=0xfffffff004004000',
    f'DEPLOYMENT_TARGET_FLAGS=-miphoneos-version-min={ios_version} -DXNU_TARGET_OS_IOS',
    f'DEPLOYMENT_LINKER_FLAGS=-Wl,-ios_version_min,{ios_version}',
    f'RC_DARWIN_KERNEL_VERSION={os.environ.get("UNIXNU_XNU_DARWIN", "25.5.0")}',
    f'RC_ProjectSourceVersion={os.environ.get("UNIXNU_XNU_VERSION", "12377.121.6")}',
    f'XCRUN={os.environ.get("UNIXNU_XCRUN", str(repo / "scripts/linux/xcrun"))}',
    f'HOST_CODESIGN={os.environ.get("UNIXNU_CODESIGN", str(repo / "scripts/linux/codesign"))}',
    f'HOST_CODESIGN_ALLOCATE={os.environ.get("UNIXNU_CODESIGN_ALLOCATE", "/bin/true")}',
    f'PLUTIL={os.environ.get("UNIXNU_PLUTIL", str(repo / "scripts/linux/plutil"))}',
    f'BUILD_LTO={int(options.lto)}','BOUND_CHECKS=0','BUILD_WERROR=0',f'MAKEJOBS=-j{int(os.environ.get("JOBS", 8))}',
    f'MEMORY_SIZE={host_memory}',
    'XNU_KERNEL_CHAINED_FIXUPS=1',
    'LDFLAGS_KERNEL_LTO=-miphoneos-version-min=26.0 -Wl,-mllvm,-inline-threshold=100',
    f'CFLAGS_EXTRA={flags}',
    'copyio.o_CFLAGS_ADD=-march=armv8.1-a','pcb.o_CFLAGS_ADD=-march=armv8.1-a',
    f'bsd_init.o_CFLAGS_ADD=-DXNU_SHENG_PMGR={sheng_pmgr} -DXNU_VERIFIED_ROOT_PROBE={verified_root_probe} '
    f'-DXNU_OWNER_ROOT_AUDIT={owner_root_audit} -DXNU_OWNER_ROOT_TRUST={owner_root_trust} '
    f'-DXNU_ADRENO_FIRMWARE_PROBE={adreno_firmware_probe} -DXNU_ADRENO_PM4_PROBE={adreno_pm4_probe} '
    f'-DXNU_SMMU4K_PROBE={smmu4k_probe} -DXNU_CONSTANT_UPLOADS_PROBE={constant_uploads_probe} '
    f'-DXNU_NATIVE_LEGACY_DISPLAY={native_legacy_display} -DXNU_NATIVE_OFFLINE_GPU={native_offline_gpu} '
    f'-DXNU_PERIDOT_TOUCH={peridot_touch} -DXNU_PERIDOT_PERIPHERALS={peridot_peripherals} '
    f'-DXNU_PERIDOT_IRIS={peridot_iris}',
    f'IOUserClient.cpo_CFLAGS_ADD=-DXNU_NATIVE_MOBILE_DISPLAY={native_mobile_display} '
    f'-DXNU_NATIVE_LEGACY_DISPLAY={native_legacy_display}',
    f'IOKitBSDInit.cpo_CFLAGS_ADD=-DXNU_OWNER_BOOT_MANIFEST={owner_boot_manifest}',
    f'kern_exec.o_CFLAGS_ADD=-DXNU_NATIVE_AIR_INIT={native_air_init} '
    f'-DXNU_OWNER_CACHE_MOUNT={owner_cache_mount} -DXNU_OWNER_CACHE_STARTUP={owner_cache_startup} '
    f'-DXNU_OWNER_BOOT_MANIFEST={owner_boot_manifest} -DXNU_OWNER_DATA_MOUNT={owner_data_mount} '
    f'-DXNU_NATIVE_RAM_BLOCK={native_ram_block} -DXNU_OWNER_CRYPTEX_FILES={owner_cryptex_files} '
    f'-DXNU_OWNER_UNION_SYSTEMOS={owner_union_systemos} -include {owner_data_header}',
    f'start.o_SFLAGS_ADD=-DXNU_NATIVE_ARCH_TIMER={native_arch_timer}',
    f'startup.o_CFLAGS_ADD=-DXNU_NATIVE_TRUST_CACHE={native_trust_cache}',
    f'vfs_conf.o_CFLAGS_ADD=-DMOCKFS={source_mockfs}',
    f'ubc_subr.o_CFLAGS_ADD=-DXNU_NATIVE_CS_HASH_CACHE={native_cs_hash_cache}',
    f'vm_unix.o_CFLAGS_ADD={vm_unix_types}-DXNU_OWNER_CACHE_CARRIER={owner_cache_carrier} '
    f'-DXNU_OWNER_CACHE_CARRIER_WRONG_UUID={owner_cache_carrier_wrong}',
    f'pe_init.o_CFLAGS_ADD=-DXNU_DT_PANIC_REGION={dt_panic_region}',
    f'zalloc.o_CFLAGS_ADD=-DXNU_ZONE_PGZ_ALIGNMENT_PROBE={zone_pgz_probe}',
    'LD_KERNEL_ARCHIVES='+' '.join([f'-L{sdk}/usr/local/lib/kernel','-lfirehose_kernel',
                                    *map(str,archives),*(f'-Wl,-force_load,{p}' for p in forced)]),
    'XNU_EXTERNAL_KERNEL_ARCHIVES='+' '.join(map(str,archives+forced)),
    f'OBJROOT={output}/{mode}-obj',f'SYMROOT={output}/{mode}-sym',f'DSTROOT={output}/{mode}-dst']
(output/f'{mode}-command.json').write_text(json.dumps(args,indent=2)+'\n')
with (output/f'{mode}-build.log').open('w') as log:
    result = subprocess.run(args,cwd=root,env=env,stdout=log,stderr=subprocess.STDOUT)
print('RELEASE reference exit',result.returncode,'log',output/f'{mode}-build.log',flush=True)
# The bring-up patch calls native hooks from the kernel core behind weak_import declarations; on arm64e
# the authenticated pointer of an undefined weak symbol fails the link. The private copy stubs them: this
# comparison kernel never runs, the prelink step reads its layout.
log_path = output / f'{mode}-build.log'
try:
    build_log = log_path.read_text()
except OSError as error:
    raise SystemExit(f'RELEASE reference build exited {result.returncode}, but log is missing: '
                     f'{log_path}: {error}')
require_link_phase(output / f'{mode}-obj/RELEASE_ARM64_BCM2837', options.lto,
                   result.returncode, build_log, log_path)
if result.returncode == 0:
    install_reference(output / f'{mode}-obj/RELEASE_ARM64_BCM2837/mach.release.bcm2837.unstripped',
                      identity)
    raise SystemExit(0)
stub_names = sorted(set(re.findall(
    r'^\s+"(_(?:native_[a-z0-9_]+|boot_log_rounds|'
    r'arm64_platform_(?:idle_enter|idle_resume|sleep)_hook|'
    r'sheng_sched_has_active_gpu_render|sheng_system_sleeping|'
    r'ml_static_mfree_prepare))"',
    build_log, re.M)))
undefined = set(re.findall(r'^\s+"(_[^"]+)"', build_log, re.M))
conflicts = sorted((set(stub_names) | undefined) & REQUIRED_BOARD_SYMBOLS)
if conflicts:
    raise SystemExit('required board archive symbols were unresolved: ' + ', '.join(conflicts))
if stub_names:
    functions = {
        'ml_static_mfree_prepare',
        'native_ufs_store_readv',
        'native_ufs_store_write_cached',
        'sheng_sched_has_active_gpu_render',
    }
    definitions = [
        f'int {name[1:]}(void) {{ return 0; }}\n' if name[1:] in functions
        else f'void *{name[1:]};\n'
        for name in stub_names
    ]
    (output / 'native-stubs.c').write_text(''.join(definitions))
    iphoneos = subprocess.check_output([xcrun, '--sdk', 'iphoneos', '--show-sdk-path'], text=True, env=env).strip()
    subprocess.run([xcrun, 'clang', '-arch', 'arm64e', '-mkernel', '-isysroot', iphoneos, '-c',
                    '-o', str(output / 'native-stubs.o'), str(output / 'native-stubs.c')], env=env, check=True)
    at = next(i for i, a in enumerate(args) if a.startswith('LD_KERNEL_ARCHIVES='))
    args[at] += f' -Wl,-force_load,{output}/native-stubs.o'
# Forced exports the built objects cannot provide: remove them from this private copy and link again
# (the symbols are absent from the comparison kernel either way; the first link can stop exactly there,
# and its file list is what names the objects that were built).
objects = linked_objects(output / f'{mode}-obj/RELEASE_ARM64_BCM2837', options.lto)
objects += list(map(str, archives + forced))
names = set()
strong_names = set()
for i in range(0, len(objects), 100):
    listed = subprocess.run([xcrun, 'nm', '-gUm', *objects[i:i + 100]], capture_output=True, text=True,
                            env=env, check=True)
    for line in listed.stdout.splitlines():
        match = re.search(r'\s(_[^\s]+)$', line)
        if not match:
            continue
        symbol = match.group(1)
        names.add(symbol)
        if 'undefined' not in line and ' weak ' not in f' {line} ':
            strong_names.add(symbol)
missing_board_symbols = sorted(REQUIRED_BOARD_SYMBOLS - names)
if missing_board_symbols:
    raise SystemExit('linked inputs lack required board archive symbols: ' + ', '.join(missing_board_symbols))
weak_board_symbols = sorted(REQUIRED_STRONG_BOARD_SYMBOLS - strong_names)
if weak_board_symbols:
    raise SystemExit('required board archive symbols only have weak fallback definitions: '
                     + ', '.join(weak_board_symbols))
removed = []
for filename in ('Private.exports', 'Private.arm64.exports'):
    path = output / 'source/config' / filename
    lines = path.read_text().splitlines(keepends=True)
    rejected = {line.strip() for line in lines
                if line.strip().startswith('_') and ':' not in line and not any(fnmatch.fnmatchcase(n, line.strip()) for n in names)}
    removed.extend(sorted(rejected))
    path.write_text(''.join(line for line in lines if line.strip() not in rejected))
import json as _json
record = output / 'omitted-unavailable-forced-exports.json'
previous = _json.loads(record.read_text()) if record.exists() else []
record.write_text(_json.dumps(sorted(set(previous + removed)), indent=2) + chr(10))
print('removed', len(removed), 'unavailable forced exports; linking again')
with (output / f'{mode}-build.log').open('a') as log:
    result = subprocess.run(args, cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT)
print('RELEASE reference exit', result.returncode, 'log', output / f'{mode}-build.log', flush=True)
if result.returncode:
    second_log = (output / f'{mode}-build.log').read_text(errors='replace').splitlines()
    diag = [line for line in second_log if 'error:' in line or 'Undefined symbols' in line or line.startswith('  "_')]
    if diag:
        print('RELEASE reference diagnostics:\n' + '\n'.join(diag[-40:]), file=sys.stderr, flush=True)
    print('RELEASE reference log tail:\n' + '\n'.join(second_log[-80:]), file=sys.stderr, flush=True)
    raise SystemExit(result.returncode)
built = output / f'{mode}-obj/RELEASE_ARM64_BCM2837/mach.release.bcm2837.unstripped'
install_reference(built, identity)
