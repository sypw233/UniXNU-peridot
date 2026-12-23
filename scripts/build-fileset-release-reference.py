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

repo = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--tree', required=True, type=Path, help='prepared XNU build tree of the OS profile')
parser.add_argument('--lto', action='store_true', help='enable the RELEASE default link-time optimization')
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


def source_identity():
    digest = hashlib.sha256()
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
        'XNU_OWNER_DATA_VOLUME_UUID',
    ):
        digest.update(f'{name}={os.environ.get(name, "")}'.encode() + b'\0')
    return digest.hexdigest()


identity = source_identity()
stamp = output / 'source-state.sha256'
if final.is_file() and stamp.is_file() and stamp.read_text().strip() == identity:
    print(f'reference present for current sources: {final}')
    raise SystemExit(0)
if output.exists():
    build_root = (root / 'build/xnu').resolve()
    output_resolved = output.resolve()
    if build_root not in output_resolved.parents:
        raise SystemExit(f'refusing to replace reference output outside {build_root}: {output_resolved}')
    print(f'replacing stale reference build for source state {identity[:16]}')
    shutil.rmtree(output_resolved)
output.mkdir(parents=True, exist_ok=True)
if not source.exists():
    shutil.copytree(root/'.cache/xnu-work', source, symlinks=True,
                    ignore=shutil.ignore_patterns('.git'))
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
    helper.rewrite_sources()
    manifest = {str(p.relative_to(source)): hashlib.sha256(p.read_bytes()).hexdigest()
                for p in source.rglob('*') if p.is_file()}
    (output/'source-sha256.json').write_text(json.dumps(manifest,indent=2)+'\n')
archives = [root/'build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a']
forced = [root/f'build/{folder}/{name}' for folder,name in (
    ('libpthread-kernel','libpthread_kernel.a'),('armdt-platform','libArmDTPlatform.a'),('armcpu','libArmCpu.a'))]
source_storage = root/'build/sheng-source-storage/libShengSourceStorage.a'
if source_storage.is_file():
    archives.append(source_storage)
    forced.append(source_storage)
# The XNU bring-up patch calls sheng_pmgr_run() from bsd_init. The reference
# kernel only needs its layout, but the symbol must still be present so the
# same link succeeds and the prelink report can audit the PMGR bridge.
platform_power = root/'build/sheng-platform-power/libShengPlatformPower.a'
if not platform_power.is_file():
    raise SystemExit(f'missing required PMGR archive: {platform_power}')
archives.append(platform_power)
forced.append(platform_power)
assert all(p.is_file() for p in archives+forced)
host_memory = os.sysconf('SC_PHYS_PAGES') * os.sysconf('SC_PAGE_SIZE')
host_cpus = os.cpu_count() or 1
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
firehose = sdk / 'usr/local/lib/kernel/libfirehose_kernel.a'
if sys.platform == 'linux' and not firehose.is_file():
    subprocess.run(['bash', repo / 'scripts/build-firehose.sh'], cwd=repo, env=env, check=True)
host_queries = {
    'hw.physicalcpu': str(host_cpus),
    'hw.logicalcpu': str(host_cpus),
    'hw.memsize': str(host_memory),
}
for makefile in (source / 'Makefile', source / 'makedefs/MakeInc.top'):
    contents = makefile.read_text()
    for query, value in host_queries.items():
        contents = contents.replace(f'/usr/sbin/sysctl -n {query}', f'printf {value}')
    makefile.write_text(contents)
owner_data_header = root / 'build/xnu/owner-data-volume.h'
owner_data_uuid = os.environ.get('XNU_OWNER_DATA_VOLUME_UUID')
if owner_data_uuid or owner_data_header.is_file():
    owner_data_header.parent.mkdir(parents=True, exist_ok=True)
    if not owner_data_header.is_file():
        owner_data_header.write_text(
            f'#define XNU_OWNER_DATA_VOLUME_UUID "{owner_data_uuid.upper()}"\n')
    elif owner_data_uuid:
        # Build scripts generate a shared header with the cache and root
        # volume UUIDs as well. Preserve those definitions and keep the
        # configured data UUID authoritative for this comparison kernel.
        lines = owner_data_header.read_text().splitlines(keepends=True)
        expected = f'#define XNU_OWNER_DATA_VOLUME_UUID "{owner_data_uuid.upper()}"\n'
        replaced = False
        for index, line in enumerate(lines):
            if line.startswith('#define XNU_OWNER_DATA_VOLUME_UUID '):
                lines[index] = expected
                replaced = True
        if not replaced:
            lines.insert(0, expected)
        owner_data_header.write_text(''.join(lines))
flags = ('-Wno-reserved-identifier -Wno-pre-c11-compat '
         '-Wno-missing-designated-field-initializers -Wno-suggest-override '
         '-Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override '
         '-Wno-ms-bitfield-padding -DXNU_NATIVE_PAN=1 -DXNU_SOURCE_CORECRYPTO14=1 '
         '-DXNU_SHENG_PMGR=1 -DXNU_BOOT_PROGRESS=0')
if owner_data_header.is_file():
    flags += f' -include {owner_data_header}'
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
    f'BUILD_LTO={int(options.lto)}','BOUND_CHECKS=0','BUILD_WERROR=0','MAKEJOBS=-j8',
    f'MEMORY_SIZE={host_memory}',
    'XNU_KERNEL_CHAINED_FIXUPS=1',
    'LDFLAGS_KERNEL_LTO=-miphoneos-version-min=26.0 -Wl,-mllvm,-inline-threshold=100',
    f'CFLAGS_EXTRA={flags}',
    'copyio.o_CFLAGS_ADD=-march=armv8.1-a','pcb.o_CFLAGS_ADD=-march=armv8.1-a',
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
build_log = (output / f'{mode}-build.log').read_text()
stub_names = sorted(set(re.findall(
    r'^\s+"(_(?:native_[a-z0-9_]+|boot_log_rounds|'
    r'arm64_platform_(?:idle_enter|idle_resume|sleep)_hook|'
    r'sheng_sched_has_active_gpu_render|sheng_system_sleeping|'
    r'ml_static_mfree_prepare))"',
    build_log, re.M)))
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
    iphoneos = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True, env=env).strip()
    subprocess.run(['xcrun', 'clang', '-arch', 'arm64e', '-mkernel', '-isysroot', iphoneos, '-c',
                    '-o', str(output / 'native-stubs.o'), str(output / 'native-stubs.c')], env=env, check=True)
    at = next(i for i, a in enumerate(args) if a.startswith('LD_KERNEL_ARCHIVES='))
    args[at] += f' -Wl,-force_load,{output}/native-stubs.o'
# Forced exports the built objects cannot provide: remove them from this private copy and link again
# (the symbols are absent from the comparison kernel either way; the first link can stop exactly there,
# and its file list is what names the objects that were built).
objects = (output / f'{mode}-obj/RELEASE_ARM64_BCM2837/link.filelist').read_text().splitlines()
names = set()
for i in range(0, len(objects), 100):
    listed = subprocess.run(['xcrun', 'nm', '-gUj', *objects[i:i + 100]], capture_output=True, text=True,
                            env=env, check=True)
    names.update(symbol for symbol in listed.stdout.splitlines() if symbol.startswith('_') and ' ' not in symbol)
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
    raise SystemExit(result.returncode)
import shutil as _shutil
built = output / f'{mode}-obj/RELEASE_ARM64_BCM2837/mach.release.bcm2837.unstripped'
_shutil.copyfile(built, final)
stamp.write_text(identity + '\n')
print('reference', final)
